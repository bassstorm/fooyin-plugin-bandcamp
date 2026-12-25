#include "bandcampfooyintestfixtures.h"
#include "bandcamplogcapture.h"
#include "bandcamptrackwriteplanner_p.h"

#include <QtTest>

using namespace Qt::StringLiterals;
using namespace Fooyin::Bandcamp;
using namespace BandcampFooyinTest;

class BandcampTrackWritePlannerTests : public QObject
{
    Q_OBJECT

private slots:
    void importPreservesResidentsAndOccurrenceOrder();
    void reimportKeepsResidentTrackTotalAndAppliesDeclaredTotalToNewTracks();
    void importCountsRepeatedNewTracksOnce();
    void importSkipsUnchangedAndIdlessResidents();
    void importRepairsPersistedLossyBitDepth_data();
    void importRepairsPersistedLossyBitDepth();
    void importMergesObservedStreamProperties();
    void refreshEvaluatesAgainstCommitTime();
    void streamPropertiesHandleMissingAndUnchangedResidents();
    void recordsChangesWithoutEmittingDiagnostics();
};

void BandcampTrackWritePlannerTests::importPreservesResidentsAndOccurrenceOrder()
{
    const Fooyin::Track resident = residentWithUserEdits(700);
    const BandcampImportTrack first{memberTrack(), {}};
    const BandcampImportTrack second{memberTrack(42, OtherSignedStream), {}};
    const BandcampImportTrack newTrack{standaloneTrack(), {}};
    const QHash<qint64, Fooyin::Track> residents{{42, resident}};

    const auto plan = Private::planImport({first, newTrack, second, newTrack}, {}, residents, false);
    QCOMPARE(plan.output.size(), std::size_t{4});
    QCOMPARE(plan.writeTargets.size(), std::size_t{1});
    QCOMPARE(plan.newIdentityCount, qsizetype{1});
    const auto& write = plan.writeTargets.front();
    QCOMPARE(write.id(), 700);
    QCOMPARE(write.libraryId(), 12);
    QCOMPARE(write.filepath(), u"bandcamp://track/42"_s);
    QCOMPARE(write.title(), resident.title());
    QCOMPARE(write.artists(), resident.artists());
    QCOMPARE(write.album(), resident.album());
    QCOMPARE(write.albumArtists(), resident.albumArtists());
    QCOMPARE(write.date(), resident.date());
    QCOMPARE(write.trackNumber(), resident.trackNumber());
    QCOMPARE(write.trackTotal(), resident.trackTotal());
    QCOMPARE(write.playCount(), resident.playCount());
    QCOMPARE(write.rating(), resident.rating());
    QCOMPARE(write.isLoved(), resident.isLoved());
    QCOMPARE(write.firstPlayed(), resident.firstPlayed());
    QCOMPARE(write.lastPlayed(), resident.lastPlayed());
    QCOMPARE(write.extraTag(u"MOOD"_s), resident.extraTag(u"MOOD"_s));
    QCOMPARE(write.extraTag(u"COVERART"_s), resident.extraTag(u"COVERART"_s));
    QCOMPARE(write.hash(), resident.hash());
    QCOMPARE(write.extraProperties().value(u"_USER_PROPERTY"_s), u"retain me"_s);
    QCOMPARE(write.extraProperties().value(BandcampStreamUrlProperty), SignedStream);
    QCOMPARE(plan.output[0].extraProperties().value(BandcampStreamUrlProperty), SignedStream);
    QCOMPARE(plan.output[1].filepath(), u"bandcamp://track/43"_s);
    QCOMPARE(plan.output[2].id(), resident.id());
    QCOMPARE(plan.output[2].extraProperties().value(BandcampStreamUrlProperty), OtherSignedStream);
    QCOMPARE(plan.output[3].filepath(), plan.output[1].filepath());
    QCOMPARE(resident.extraProperties().value(BandcampStreamUrlProperty), u"https://cdn.example.com/old.mp3?sig=old"_s);
}

void BandcampTrackWritePlannerTests::reimportKeepsResidentTrackTotalAndAppliesDeclaredTotalToNewTracks()
{
    // A resident imported while the release declared eight members keeps that total on re-import.
    Fooyin::Track resident = makeFooyinTrack(memberTrack(42, u"https://cdn.example.com/old.mp3?sig=old"_s));
    resident.setId(700);
    resident.setLibraryId(12);

    // A later relaxed resolution observes a different declared total for the same release.
    BandcampResolvedTrack existing = memberTrack(42);
    existing.album->trackTotal     = 3;
    BandcampResolvedTrack added    = memberTrack(43);
    added.album->trackTotal        = 3;

    const auto plan = Private::planImport({{existing, {}}, {added, {}}}, {}, {{42, resident}}, false);
    QCOMPARE(plan.writeTargets.size(), std::size_t{1});
    QCOMPARE(plan.writeTargets.front().id(), 700);
    // The resident keeps the total it was imported with rather than the newly declared one.
    QCOMPARE(plan.writeTargets.front().trackTotal(), u"8"_s);
    QCOMPARE(plan.output.front().trackTotal(), u"8"_s);
    // A newly admitted sibling receives the newly declared total.
    QCOMPARE(plan.output.at(1).filepath(), u"bandcamp://track/43"_s);
    QCOMPARE(plan.output.at(1).trackTotal(), u"3"_s);
    QCOMPARE(plan.newIdentityCount, qsizetype{1});
}

void BandcampTrackWritePlannerTests::importCountsRepeatedNewTracksOnce()
{
    const QList<BandcampImportTrack> incoming(600, BandcampImportTrack{standaloneTrack(), {}});
    const auto plan = Private::planImport(incoming, {}, {}, false);
    QCOMPARE(plan.output.size(), std::size_t{600});
    QCOMPARE(plan.newIdentityCount, qsizetype{1});
    QVERIFY(plan.writeTargets.empty());
    for(const auto& track : plan.output) {
        QVERIFY(track.id() <= 0);
        QCOMPARE(track.filepath(), u"bandcamp://track/43"_s);
        QVERIFY(!track.hash().isEmpty());
    }
}

void BandcampTrackWritePlannerTests::importSkipsUnchangedAndIdlessResidents()
{
    Fooyin::Track unchanged = makeFooyinTrack(memberTrack());
    unchanged.setId(700);
    auto plan = Private::planImport({{memberTrack(), {}}}, {}, {{42, unchanged}}, false);
    QVERIFY(plan.writeTargets.empty());
    QCOMPARE(plan.newIdentityCount, qsizetype{0});
    QCOMPARE(plan.output.front().id(), 700);

    Fooyin::Track idless = residentWithUserEdits(0);
    plan                 = Private::planImport({{memberTrack(), {}}}, {}, {{42, idless}}, false);
    QVERIFY(plan.writeTargets.empty());
    QCOMPARE(plan.newIdentityCount, qsizetype{1});
    QCOMPARE(plan.output.front().title(), idless.title());
    QCOMPARE(plan.output.front().hash(), idless.hash());
}

void BandcampTrackWritePlannerTests::importRepairsPersistedLossyBitDepth_data()
{
    QTest::addColumn<bool>("observeEncoding");
    QTest::newRow("failed-probe") << false;
    QTest::newRow("observed-lossy") << true;
}

void BandcampTrackWritePlannerTests::importRepairsPersistedLossyBitDepth()
{
    QFETCH(bool, observeEncoding);
    Fooyin::Track resident = residentWithUserEdits(702);
    resident.setCodec(u"MP3"_s);
    resident.setEncoding(observeEncoding ? QString{} : u"Lossy"_s);
    resident.setBitDepth(32);
    BandcampImportTrack imported{memberTrack(), {}};
    if(observeEncoding) {
        imported.streamProperties.encoding = u"Lossy"_s;
        imported.streamProperties.bitDepth = 32;
    }

    const auto plan = Private::planImport({imported}, {}, {{42, resident}}, false);
    QCOMPARE(plan.writeTargets.size(), std::size_t{1});
    const auto& written = plan.writeTargets.front();
    QCOMPARE(written.bitDepth(), -1);
    QCOMPARE(written.encoding(), u"Lossy"_s);
    QCOMPARE(written.title(), resident.title());
    QCOMPARE(written.album(), resident.album());
    QCOMPARE(written.extraTag(u"MOOD"_s), resident.extraTag(u"MOOD"_s));
    QCOMPARE(written.extraProperties().value(u"_USER_PROPERTY"_s), u"retain me"_s);
    QCOMPARE(written.hash(), resident.hash());
    QCOMPARE(plan.output.front().bitDepth(), -1);
    QCOMPARE(resident.bitDepth(), 32);
}

void BandcampTrackWritePlannerTests::importMergesObservedStreamProperties()
{
    Fooyin::Track resident = residentWithUserEdits(707);
    resident.setBitDepth(24);
    resident.setBitrate(320);
    resident.setEncoding(u"User encoding"_s);
    BandcampImportTrack imported{memberTrack(), {}};
    imported.streamProperties.codec      = u"AAC"_s;
    imported.streamProperties.sampleRate = 48'000;
    imported.streamProperties.channels   = 2;

    const auto plan = Private::planImport({imported}, {}, {{42, resident}}, false);
    QCOMPARE(plan.writeTargets.size(), std::size_t{1});
    const auto& written = plan.writeTargets.front();
    QCOMPARE(written.title(), resident.title());
    QCOMPARE(written.extraTag(u"MOOD"_s), resident.extraTag(u"MOOD"_s));
    QCOMPARE(written.extraProperties().value(BandcampStreamUrlProperty), SignedStream);
    QCOMPARE(written.codec(), u"AAC"_s);
    QCOMPARE(written.sampleRate(), 48'000);
    QCOMPARE(written.channels(), 2);
    QCOMPARE(written.bitDepth(), 24);
    QCOMPARE(written.bitrate(), 320);
    QCOMPARE(written.encoding(), u"User encoding"_s);
}

void BandcampTrackWritePlannerTests::refreshEvaluatesAgainstCommitTime()
{
    constexpr qint64 nowMs        = 2'000'000'000'000;
    const auto fresh              = resolvedTransport(memberTrack(42, signedStream(nowMs + 10'000)));
    const auto older              = resolvedTransport(memberTrack(43, signedStream(nowMs + 5'000)));
    const auto unchanged          = resolvedTransport(memberTrack(44, signedStream(nowMs + 10'000)));
    const auto expired            = resolvedTransport(memberTrack(45, signedStream(nowMs)));
    const auto missing            = resolvedTransport(memberTrack(46, signedStream(nowMs + 10'000)));
    Fooyin::Track changedResident = residentWithUserEdits(801);
    changedResident.setCodec(u"Resident codec"_s);
    changedResident.setEncoding(u"Resident encoding"_s);
    changedResident.setSampleRate(96'000);
    changedResident.setChannels(2);
    changedResident.setBitDepth(24);
    changedResident.setBitrate(320);
    Fooyin::Track newerResident   = makeFooyinTrack(memberTrack(43, signedStream(nowMs + 20'000)));
    Fooyin::Track sameResident    = makeFooyinTrack(memberTrack(44, signedStream(nowMs + 10'000)));
    Fooyin::Track expiredResident = makeFooyinTrack(memberTrack(45, signedStream(nowMs + 1'000)));
    newerResident.setId(802);
    sameResident.setId(803);
    expiredResident.setId(804);
    const QHash<qint64, Fooyin::Track> residents{
        {42, changedResident}, {43, newerResident}, {44, sameResident}, {45, expiredResident}};

    const auto plan
        = Private::planRefreshRelease({fresh, fresh, older, unchanged, expired, missing}, residents, nowMs, false);
    QCOMPARE(plan.writeTargets.size(), std::size_t{1});
    QCOMPARE(plan.output.size(), std::size_t{1});
    const auto& updated = plan.output.front();
    QCOMPARE(updated.title(), changedResident.title());
    QCOMPARE(updated.extraTag(u"MOOD"_s), changedResident.extraTag(u"MOOD"_s));
    QCOMPARE(bandcampStreamProperties(updated), bandcampStreamProperties(changedResident));
    QCOMPARE(updated.extraProperties().value(BandcampStreamUrlProperty), fresh.streamUrl);
    QVERIFY(plan.refreshEvaluation);
    QCOMPARE(plan.refreshEvaluation->evaluated, qsizetype{6});
    QCOMPARE(plan.refreshEvaluation->skippedMissing, qsizetype{1});
    QCOMPARE(plan.refreshEvaluation->skippedExpired, qsizetype{1});
    QCOMPARE(plan.refreshEvaluation->skippedOlder, qsizetype{1});
    QCOMPARE(plan.refreshEvaluation->unchanged, qsizetype{1});
}

void BandcampTrackWritePlannerTests::streamPropertiesHandleMissingAndUnchangedResidents()
{
    const Fooyin::Track resident = residentWithUserEdits(714);
    const QHash<qint64, Fooyin::Track> residents{{42, resident}};
    QVERIFY(!Private::planStreamProperties(43, {}, residents, false));
    QVERIFY(!Private::planStreamProperties(42, {}, {{42, residentWithUserEdits(0)}}, false));

    const auto unchanged = Private::planStreamProperties(42, {}, residents, false);
    QVERIFY(unchanged);
    QVERIFY(unchanged->writeTargets.empty());
    QCOMPARE(unchanged->output.size(), std::size_t{1});

    const auto changed = Private::planStreamProperties(42, {.bitrate = 192}, residents, false);
    QVERIFY(changed);
    QCOMPARE(changed->writeTargets.size(), std::size_t{1});
    QCOMPARE(changed->output.front().bitrate(), 192);
    QCOMPARE(changed->output.front().title(), resident.title());
    QCOMPARE(changed->output.front().extraProperties().value(BandcampStreamUrlProperty),
             resident.extraProperties().value(BandcampStreamUrlProperty));
}

void BandcampTrackWritePlannerTests::recordsChangesWithoutEmittingDiagnostics()
{
    Fooyin::Track resident = makeFooyinTrack(memberTrack());
    resident.setId(700);
    const QHash<qint64, Fooyin::Track> residents{{42, resident}};
    const BandcampImportTrack first{memberTrack(), {}};
    const BandcampImportTrack second{memberTrack(42, OtherSignedStream), {}};
    LogCapture capture{u"fy.bandcamp.tracks.debug=true\nfy.trace.bandcamp.tracks.debug=true"_s};

    const auto quiet = Private::planImport({first, second}, {}, residents, false);
    QVERIFY(quiet.changes.isEmpty());
    QCOMPARE(quiet.writeTargets.size(), std::size_t{1});

    const auto imported = Private::planImport({first, second}, {}, residents, true);
    QCOMPARE(imported.changes.size(), qsizetype{1});
    QCOMPARE(imported.changes.front().trackId, qint64{42});
    QCOMPARE(imported.changes.front().previous.extraProperties().value(BandcampStreamUrlProperty), SignedStream);
    QCOMPARE(imported.changes.front().updated.extraProperties().value(BandcampStreamUrlProperty), SignedStream);
    QCOMPARE(imported.writeTargets.front().extraProperties().value(BandcampStreamUrlProperty), OtherSignedStream);

    const auto refreshed = Private::planRefreshRelease(
        {resolvedTransport(memberTrack()), resolvedTransport(memberTrack(42, OtherSignedStream))}, residents,
        1'000'000'000'000, true);
    QCOMPARE(refreshed.changes.size(), qsizetype{1});
    QCOMPARE(refreshed.changes.front().trackId, qint64{42});
    QCOMPARE(refreshed.changes.front().updated.extraProperties().value(BandcampStreamUrlProperty), SignedStream);
    QCOMPARE(refreshed.writeTargets.front().extraProperties().value(BandcampStreamUrlProperty), OtherSignedStream);

    const auto properties = Private::planStreamProperties(42, {.bitrate = 192}, residents, true);
    QVERIFY(properties);
    QCOMPARE(properties->changes.size(), qsizetype{1});
    QCOMPARE(properties->changes.front().trackId, qint64{42});
    QCOMPARE(properties->changes.front().previous.bitrate(), resident.bitrate());
    QCOMPARE(properties->changes.front().updated.bitrate(), 192);
    QVERIFY(capturedLogsSnapshot().isEmpty());
}

int runTrackWritePlannerTests(int argc, char** argv)
{
    BandcampTrackWritePlannerTests tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "bandcamptrackwriteplannertests.moc"
