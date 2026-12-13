#include "bandcampfakenetwork.h"
#include "bandcampfooyintrack.h"
#include "bandcamplogcapture.h"
#include "bandcampplaybackpreparation.h"
#include "bandcampprefetchcontroller.h"
#include "bandcamptestpages.h"
#include "bandcamptrackuri.h"

#include <core/player/playerdefs.h>

#include <QDateTime>
#include <QPromise>
#include <QtTest>

#include <algorithm>
#include <memory>
#include <utility>
#include <vector>

using namespace Qt::StringLiterals;
using namespace Fooyin::Bandcamp;
using namespace BandcampTestPages;

namespace {
const QString AlbumUrl{u"https://artist.bandcamp.com/album/prefetch"_s};

QString stream(qint64 expiryMs, const QString& marker = u"fresh"_s)
{
    return u"https://t4.bcbits.com/stream/prefetch?"_s + marker + u"=private&ts="_s + QString::number(expiryMs / 1000);
}

Fooyin::Track staleTrack(qint64 id, qint64 nowMs)
{
    BandcampTrack source;
    source.id        = id;
    source.title     = u"Stale track"_s;
    source.sourceUrl = AlbumUrl;
    source.streamUrl = stream(nowMs - 60'000, u"old"_s);
    return makeFooyinTrack({std::move(source), std::nullopt});
}

QByteArray entry(qint64 id, qint64 expiryMs, const QString& marker = u"resolved"_s)
{
    return "{\"id\":" + QByteArray::number(id) + ",\"title\":\"Resolved\",\"file\":{\"mp3-128\":\""
         + stream(expiryMs, marker).toUtf8() + "\"}}";
}

Fooyin::Player::UpcomingTrack upcoming(Fooyin::Track track, quint64 itemId)
{
    return {Fooyin::PlaylistTrack{std::move(track), {}, {}, 0}, false, 0, itemId};
}

class PrefetchLibrary
{
public:
    PrefetchLibrary()
    {
        api.owner         = &owner;
        api.playlistOwner = &owner;
        api.tracks        = [this]() {
            ++snapshotCalls;
            return residents;
        };
        api.playlistTracks = [](const QSet<qint64>&) {
            return Fooyin::TrackList{};
        };
        api.metadataStore = []() {
            return std::shared_ptr<Fooyin::TrackMetadataStore>{};
        };
        api.writeTrackMetadata = [this](const Fooyin::TrackList& tracks) {
            ++writeCalls;
            writes.push_back(tracks);
            auto promise = std::make_shared<QPromise<Fooyin::WriteResult>>();
            promise->start();
            promises.push_back(promise);
            return Fooyin::WriteRequest{[this]() { ++cancellations; }, promise->future()};
        };
    }

    void finishWrite(std::size_t index, Fooyin::WriteState state = Fooyin::WriteState::Completed, int failed = 0)
    {
        const qsizetype count = writes.at(index).size();
        promises.at(index)->addResult(Fooyin::WriteResult{
            state, state == Fooyin::WriteState::Completed && failed == 0 ? static_cast<int>(count) : 0, failed});
        promises.at(index)->finish();
    }

    QObject owner;
    FooyinLibraryApi api;
    Fooyin::TrackList residents;
    std::vector<Fooyin::TrackList> writes;
    std::vector<std::shared_ptr<QPromise<Fooyin::WriteResult>>> promises;
    int snapshotCalls{0};
    int writeCalls{0};
    int cancellations{0};
};

bool setPlayState(BandcampPrefetchController* controller, Fooyin::Player::PlayState state,
                  Fooyin::Player::PlayState previous = Fooyin::Player::PlayState::Stopped)
{
    return QMetaObject::invokeMethod(controller, "handlePlayStateChanged", Qt::DirectConnection,
                                     Q_ARG(Fooyin::Player::PlayState, state),
                                     Q_ARG(Fooyin::Player::PlayState, previous));
}

bool setAutoTransitions(BandcampPrefetchController* controller, bool enabled)
{
    return QMetaObject::invokeMethod(controller, "handleAutoTransitionsChanged", Qt::DirectConnection,
                                     Q_ARG(bool, enabled));
}

bool announce(BandcampPrefetchController* controller, const Fooyin::Player::UpcomingTrack& candidate)
{
    return QMetaObject::invokeMethod(controller, "handleUpcomingChanged", Qt::DirectConnection,
                                     Q_ARG(Fooyin::Player::UpcomingTrack, candidate));
}

qsizetype capturedMessageCount(const QString& event)
{
    const auto logs = capturedLogsSnapshot();
    return std::count_if(logs.cbegin(), logs.cend(),
                         [&event](const CapturedLog& log) { return log.message.contains(event); });
}

qsizetype capturedWarningCount(const QString& event)
{
    const auto logs = capturedLogsSnapshot();
    return std::count_if(logs.cbegin(), logs.cend(), [&event](const CapturedLog& log) {
        return log.type == QtWarningMsg && log.message.contains(event);
    });
}

class PrefetchControllerTests : public QObject
{
    Q_OBJECT

private slots:
    void publishedLocatorServesStaleForegroundBeforeAndAfterPersistence();
    void announcedBeforePlayingStartsWhenPlaybackBegins();
    void pauseAndResumeRetainedCandidate();
    void autoTransitionsReenabledResumeRetainedCandidate();
    void clearedUpcomingDoesNotResume_data();
    void clearedUpcomingDoesNotResume();
    void overlapOrderingsRemainIndependent();
    void unusableResultCooldownDoesNotBlockForeground_data();
    void unusableResultCooldownDoesNotBlockForeground();
    void gatewayWriteFailureWarnsOnce();
    void prefetchCooldownExpires();
    void debounceAndStartGatesCollapseSpeculativeStarts();
    void observedHostInvalidationsCancelImmediately_data();
    void observedHostInvalidationsCancelImmediately();
    void shutdownCancelsWorkAndPreservesHandoff();
};

void PrefetchControllerTests::publishedLocatorServesStaleForegroundBeforeAndAfterPersistence()
{
    LogCapture capture(u"fy.bandcamp.tracks.debug=true\nfy.trace.bandcamp.tracks.debug=true"_s);
    const qint64 nowMs = (QDateTime::currentMSecsSinceEpoch() / 1000) * 1000;
    FakeNetworkManager network;
    BandcampResolutionService service{&network};
    PrefetchLibrary library;
    Fooyin::Track announced = staleTrack(501, nowMs);
    announced.setId(900);
    library.residents = {announced};
    QList<QByteArray> releaseEntries;
    releaseEntries.reserve(250);
    for(qint64 id = 501; id < 751; ++id) {
        releaseEntries.append(entry(id, nowMs + 10'800'000, u"resolved%1"_s.arg(id)));
    }
    network.setResponder([releaseEntries](const QNetworkRequest&) {
        return FakeResponse{.body = albumPage(R"({"type":"album","id":40,"title":"Parent"})", releaseEntries)};
    });
    auto handoff = std::make_shared<BandcampTransportHandoff>();
    BandcampLibraryGateway gateway{library.api};
    BandcampSettings settings;
    BandcampPrefetchController controller{
        &service, &gateway, handoff, nullptr, [&settings]() { return settings; }, []() { return false; }, nullptr, 0};
    QVERIFY(setAutoTransitions(&controller, true));
    QVERIFY(setPlayState(&controller, Fooyin::Player::PlayState::Playing));
    QVERIFY(announce(&controller, upcoming(announced, 1)));

    QTRY_COMPARE(network.requested.size(), 1);
    QTRY_COMPARE(library.writeCalls, 1);
    QCOMPARE(handoff->find(501, nowMs, 60'000), std::optional<QString>{stream(nowMs + 10'800'000, u"resolved501"_s)});
    int prepared = 0;
    BandcampPlaybackPreparation before{&service, announced, {}, library.api, &controller, &gateway, handoff};
    connect(&before, &BandcampPlaybackPreparation::prepared, &before, [&](const QString&) { ++prepared; });
    before.start(nowMs);
    QCOMPARE(prepared, 1);
    QCOMPARE(network.requested.size(), 1);

    library.finishWrite(0);
    const auto completedLog = []() {
        const auto logs  = capturedLogsSnapshot();
        const auto found = std::find_if(logs.cbegin(), logs.cend(), [](const CapturedLog& log) {
            return log.message.contains(u"prefetch_completed"_s);
        });
        return found == logs.cend() ? QString{} : found->message;
    };
    QTRY_VERIFY(!completedLog().isEmpty());
    BandcampPlaybackPreparation after{&service, announced, {}, library.api, &controller, &gateway, handoff};
    connect(&after, &BandcampPlaybackPreparation::prepared, &after, [&](const QString&) { ++prepared; });
    after.start(nowMs);
    QCOMPARE(prepared, 2);
    QCOMPARE(network.requested.size(), 1);

    const auto logs      = capturedLogsSnapshot();
    const auto completed = completedLog();
    QVERIFY(completed.contains(u"album=40 track=501"_s));
    QVERIFY(completed.contains(u"elapsedMs="_s));
    QVERIFY(completed.contains(u"eligible=250"_s));
    QVERIFY(completed.contains(u"updated=1"_s));
    QCOMPARE(std::count_if(logs.cbegin(), logs.cend(),
                           [](const CapturedLog& log) { return log.message.contains(u"playback_handoff_hit"_s); }),
             2);
    for(const CapturedLog& log : logs) {
        if(log.message.contains(u"source_snapshot"_s)) {
            continue;
        }
        QVERIFY2(!log.message.contains(u"resolved501=private"_s), qPrintable(log.message));
        QVERIFY2(!log.message.contains(u"t4.bcbits.com/stream"_s), qPrintable(log.message));
        QVERIFY2(!log.message.contains(u"&ts="_s), qPrintable(log.message));
    }
}

void PrefetchControllerTests::announcedBeforePlayingStartsWhenPlaybackBegins()
{
    const qint64 nowMs = (QDateTime::currentMSecsSinceEpoch() / 1000) * 1000;
    FakeNetworkManager network;
    BandcampResolutionService service{&network};
    PrefetchLibrary library;
    Fooyin::Track announced = staleTrack(511, nowMs);
    announced.setId(940);
    library.residents = {announced};
    network.setResponder([nowMs](const QNetworkRequest&) {
        return FakeResponse{
            .body = albumPage(R"({"type":"album","id":40,"title":"Parent"})", {entry(511, nowMs + 10'800'000)})};
    });
    auto handoff = std::make_shared<BandcampTransportHandoff>();
    BandcampLibraryGateway gateway{library.api};
    BandcampSettings settings;
    BandcampPrefetchController controller{
        &service, &gateway, handoff, nullptr, [&settings]() { return settings; }, []() { return false; }, nullptr, 0};

    QVERIFY(setAutoTransitions(&controller, true));
    QVERIFY(announce(&controller, upcoming(announced, 1)));
    QCOMPARE(network.requested.size(), 0);
    QVERIFY(setPlayState(&controller, Fooyin::Player::PlayState::Playing));

    QTRY_COMPARE(network.requested.size(), 1);
    QTRY_COMPARE(library.writeCalls, 1);
    library.finishWrite(0);
    QTRY_COMPARE(handoff->find(511, nowMs, 60'000), std::optional<QString>{stream(nowMs + 10'800'000, u"resolved"_s)});
}

void PrefetchControllerTests::pauseAndResumeRetainedCandidate()
{
    const qint64 nowMs = (QDateTime::currentMSecsSinceEpoch() / 1000) * 1000;
    FakeNetworkManager network;
    BandcampResolutionService service{&network};
    PrefetchLibrary library;
    Fooyin::Track announced = staleTrack(512, nowMs);
    announced.setId(941);
    library.residents = {announced};
    network.setResponder([nowMs](const QNetworkRequest&) {
        return FakeResponse{
            .body         = albumPage(R"({"type":"album","id":40,"title":"Parent"})", {entry(512, nowMs + 10'800'000)}),
            .holdDelivery = true,
            .holdAfterAbort = true};
    });
    auto handoff = std::make_shared<BandcampTransportHandoff>();
    BandcampLibraryGateway gateway{library.api};
    BandcampSettings settings;
    BandcampPrefetchController controller{
        &service, &gateway, handoff, nullptr, [&settings]() { return settings; }, []() { return false; }, nullptr, 0};

    QVERIFY(setAutoTransitions(&controller, true));
    QVERIFY(setPlayState(&controller, Fooyin::Player::PlayState::Playing));
    QVERIFY(announce(&controller, upcoming(announced, 1)));
    QTRY_COMPARE(network.requested.size(), 1);
    QVERIFY(setPlayState(&controller, Fooyin::Player::PlayState::Paused, Fooyin::Player::PlayState::Playing));
    network.finishAbortedReplies();
    QTRY_COMPARE(network.liveReplyCount(), qsizetype{0});
    QVERIFY(setPlayState(&controller, Fooyin::Player::PlayState::Playing, Fooyin::Player::PlayState::Paused));

    QTRY_COMPARE(network.requested.size(), 2);
    QVERIFY(network.replies().at(1));
    network.replies().at(1)->releaseDelivery();
    QTRY_COMPARE(library.writeCalls, 1);
    QVERIFY(setPlayState(&controller, Fooyin::Player::PlayState::Paused, Fooyin::Player::PlayState::Playing));
    QVERIFY(announce(&controller, upcoming(staleTrack(514, nowMs), 2)));
    QCOMPARE(library.cancellations, 0);
    library.finishWrite(0);
}

void PrefetchControllerTests::autoTransitionsReenabledResumeRetainedCandidate()
{
    const qint64 nowMs = (QDateTime::currentMSecsSinceEpoch() / 1000) * 1000;
    FakeNetworkManager network;
    BandcampResolutionService service{&network};
    PrefetchLibrary library;
    Fooyin::Track announced = staleTrack(513, nowMs);
    announced.setId(942);
    library.residents = {announced};
    network.setResponder([nowMs](const QNetworkRequest&) {
        return FakeResponse{
            .body = albumPage(R"({"type":"album","id":40,"title":"Parent"})", {entry(513, nowMs + 10'800'000)})};
    });
    auto handoff = std::make_shared<BandcampTransportHandoff>();
    BandcampLibraryGateway gateway{library.api};
    BandcampSettings settings;
    BandcampPrefetchController controller{
        &service, &gateway, handoff, nullptr, [&settings]() { return settings; }, []() { return false; }, nullptr, 40};

    QVERIFY(setAutoTransitions(&controller, true));
    QVERIFY(setPlayState(&controller, Fooyin::Player::PlayState::Playing));
    QVERIFY(announce(&controller, upcoming(announced, 1)));
    QVERIFY(setAutoTransitions(&controller, false));
    QTest::qWait(60);
    QCOMPARE(network.requested.size(), 0);
    QVERIFY(setAutoTransitions(&controller, true));

    QTRY_COMPARE(network.requested.size(), 1);
    QTRY_COMPARE(library.writeCalls, 1);
    library.finishWrite(0);
}

void PrefetchControllerTests::clearedUpcomingDoesNotResume_data()
{
    QTest::addColumn<bool>("absent");
    QTest::newRow("absent") << true;
    QTest::newRow("non-bandcamp") << false;
}

void PrefetchControllerTests::clearedUpcomingDoesNotResume()
{
    QFETCH(bool, absent);
    const qint64 nowMs = (QDateTime::currentMSecsSinceEpoch() / 1000) * 1000;
    FakeNetworkManager network;
    BandcampResolutionService service{&network};
    PrefetchLibrary library;
    Fooyin::Track announced = staleTrack(514, nowMs);
    network.setResponder([nowMs](const QNetworkRequest&) {
        return FakeResponse{
            .body = albumPage(R"({"type":"album","id":40,"title":"Parent"})", {entry(514, nowMs + 10'800'000)})};
    });
    auto handoff = std::make_shared<BandcampTransportHandoff>();
    BandcampLibraryGateway gateway{library.api};
    BandcampSettings settings;
    BandcampPrefetchController controller{
        &service, &gateway, handoff, nullptr, [&settings]() { return settings; }, []() { return false; }, nullptr, 0};

    QVERIFY(setAutoTransitions(&controller, true));
    QVERIFY(setPlayState(&controller, Fooyin::Player::PlayState::Playing));
    QVERIFY(announce(&controller, upcoming(announced, 1)));
    if(absent) {
        QVERIFY(announce(&controller, upcoming(Fooyin::Track{}, 0)));
    }
    else {
        Fooyin::Track local;
        local.setFilePath(u"/music/local.flac"_s);
        QVERIFY(announce(&controller, upcoming(std::move(local), 2)));
    }
    QVERIFY(setPlayState(&controller, Fooyin::Player::PlayState::Paused, Fooyin::Player::PlayState::Playing));
    QVERIFY(setPlayState(&controller, Fooyin::Player::PlayState::Playing, Fooyin::Player::PlayState::Paused));
    QTest::qWait(30);
    QCOMPARE(network.requested.size(), 0);
}

void PrefetchControllerTests::overlapOrderingsRemainIndependent()
{
    for(const bool prefetchFirst : {true, false}) {
        for(const bool longFirst : {false, true}) {
            const qint64 nowMs = (QDateTime::currentMSecsSinceEpoch() / 1000) * 1000;
            FakeNetworkManager network;
            BandcampResolutionService service{&network};
            PrefetchLibrary library;
            Fooyin::Track announced = staleTrack(502, nowMs);
            announced.setId(910);
            library.residents = {announced};
            int responseIndex = 0;
            network.setResponder([&responseIndex, nowMs](const QNetworkRequest&) {
                const int index = responseIndex++;
                return FakeResponse{.body         = albumPage(R"({"type":"album","id":40,"title":"Parent"})",
                                                              {entry(502, nowMs + (index == 0 ? 7'200'000 : 10'800'000),
                                                             index == 0 ? u"short"_s : u"long"_s)}),
                                    .holdDelivery = true};
            });
            auto handoff = std::make_shared<BandcampTransportHandoff>();
            BandcampLibraryGateway gateway{library.api};
            BandcampSettings settings;
            BandcampPrefetchController controller{
                &service, &gateway, handoff, nullptr, [&settings]() { return settings; }, []() { return false; },
                nullptr,  0};
            QVERIFY(setAutoTransitions(&controller, true));
            QVERIFY(setPlayState(&controller, Fooyin::Player::PlayState::Playing));
            BandcampPlaybackPreparation foreground{&service,    announced, {},     library.api,
                                                   &controller, &gateway,  handoff};
            int foregroundPrepared = 0;
            connect(&foreground, &BandcampPlaybackPreparation::prepared, &foreground,
                    [&](const QString&) { ++foregroundPrepared; });

            if(prefetchFirst) {
                QVERIFY(announce(&controller, upcoming(announced, 1)));
                QTRY_COMPARE(network.requested.size(), 1);
                foreground.start(nowMs);
            }
            else {
                foreground.start(nowMs);
                QTRY_COMPARE(network.requested.size(), 1);
                QVERIFY(announce(&controller, upcoming(announced, 1)));
            }
            QTRY_COMPARE(network.requested.size(), 2);
            const qsizetype firstReply  = longFirst ? 1 : 0;
            const qsizetype secondReply = longFirst ? 0 : 1;
            QVERIFY(network.replies().at(firstReply));
            network.replies().at(firstReply)->releaseDelivery();
            QTRY_VERIFY(handoff->find(502, nowMs, 60'000));
            QTRY_COMPARE(library.writeCalls, 1);
            library.finishWrite(0);
            library.residents = library.writes.at(0);
            QVERIFY(network.replies().at(secondReply));
            network.replies().at(secondReply)->releaseDelivery();
            QTRY_COMPARE(foregroundPrepared, 1);
            QTRY_COMPARE(network.requested.size(), 2);
            QTRY_COMPARE(handoff->find(502, nowMs, 60'000),
                         std::optional<QString>{stream(nowMs + 10'800'000, u"long"_s)});
            if(longFirst) {
                QTest::qWait(20);
                QCOMPARE(library.writeCalls, 1);
            }
            else {
                QTRY_COMPARE(library.writeCalls, 2);
                library.finishWrite(1);
            }
        }
    }
}

void PrefetchControllerTests::unusableResultCooldownDoesNotBlockForeground_data()
{
    QTest::addColumn<int>("triggerState");
    QTest::newRow("omitted-trigger") << 0;
    QTest::newRow("expired-trigger") << 1;
    QTest::newRow("inside-refresh-window") << 2;
}

void PrefetchControllerTests::unusableResultCooldownDoesNotBlockForeground()
{
    QFETCH(int, triggerState);
    LogCapture capture(u"fy.bandcamp.tracks.debug=true\nfy.trace.bandcamp.tracks.debug=true"_s);
    const qint64 nowMs = (QDateTime::currentMSecsSinceEpoch() / 1000) * 1000;
    FakeNetworkManager network;
    BandcampResolutionService service{&network};
    PrefetchLibrary library;
    Fooyin::Track announced = staleTrack(504, nowMs);
    Fooyin::Track sibling   = staleTrack(905, nowMs);
    sibling.setId(950);
    library.residents = {sibling};
    bool foreground   = false;
    network.setResponder([&foreground, triggerState, nowMs](const QNetworkRequest&) {
        QList<QByteArray> tracks;
        if(foreground) {
            tracks.append(entry(504, nowMs + 10'800'000, u"foreground"_s));
        }
        else {
            tracks.append(entry(905, nowMs + 10'800'000, u"sibling"_s));
            if(triggerState == 1) {
                tracks.append(entry(504, nowMs - 1'000, u"expired"_s));
            }
            else if(triggerState == 2) {
                tracks.append(entry(504, nowMs + 60'000, u"short"_s));
            }
        }
        return FakeResponse{.body = albumPage(R"({"type":"album","id":40,"title":"Parent"})", tracks)};
    });
    auto handoff = std::make_shared<BandcampTransportHandoff>();
    BandcampLibraryGateway gateway{library.api};
    BandcampSettings settings;
    BandcampPrefetchController controller{
        &service, &gateway, handoff, nullptr, [&settings]() { return settings; }, []() { return false; }, nullptr, 0};
    int operationsFinished = 0;
    connect(&service, &BandcampResolutionService::operationFinished, &controller,
            [&](const BandcampOperationSummary&) { ++operationsFinished; });
    QVERIFY(setAutoTransitions(&controller, true));
    QVERIFY(setPlayState(&controller, Fooyin::Player::PlayState::Playing));
    QVERIFY(announce(&controller, upcoming(announced, 41)));
    QTRY_COMPARE(network.requested.size(), 1);
    QTRY_COMPARE(operationsFinished, 1);
    QTRY_COMPARE(library.writeCalls, 1);
    QCOMPARE(library.writes.front().size(), std::size_t{1});
    QCOMPARE(library.writes.front().front().id(), 950);
    QCOMPARE(library.writes.front().front().filepath(), bandcampTrackUri(905));
    QCOMPARE(library.writes.front().front().extraProperties().value(BandcampSourceUrlProperty), AlbumUrl);
    QVERIFY(handoff->find(905, nowMs, 60'000));

    const QString expectedReason
        = triggerState == 0 ? QStringLiteral("The resolved release omitted the announced track.")
        : triggerState == 1 ? QStringLiteral("The resolved locator has no usable future expiry.")
                            : QStringLiteral("The resolved locator is still inside the refresh window.");
    QTRY_COMPARE(capturedMessageCount(expectedReason), qsizetype{1});
    QCOMPARE(capturedMessageCount(u"prefetch_failed"_s), qsizetype{1});
    QCOMPARE(capturedMessageCount(u"prefetch_completed"_s), qsizetype{0});

    int siblingPrepared = 0;
    BandcampPlaybackPreparation siblingPlayback{&service, sibling, {}, library.api, &controller, &gateway, handoff};
    connect(&siblingPlayback, &BandcampPlaybackPreparation::prepared, &siblingPlayback,
            [&](const QString&) { ++siblingPrepared; });
    siblingPlayback.start(nowMs);
    QCOMPARE(siblingPrepared, 1);
    QCOMPARE(network.requested.size(), 1);
    library.finishWrite(0);
    const auto siblingsCompleted = []() {
        const auto logs  = capturedLogsSnapshot();
        const auto found = std::find_if(logs.cbegin(), logs.cend(), [](const CapturedLog& log) {
            return log.message.contains(u"prefetch_siblings_completed"_s);
        });
        return found == logs.cend() ? QString{} : found->message;
    };
    QTRY_VERIFY(!siblingsCompleted().isEmpty());
    QVERIFY(siblingsCompleted().contains(u"elapsedMs="_s));
    QVERIFY(siblingsCompleted().contains(triggerState == 2 ? u"eligible=2"_s : u"eligible=1"_s));
    QVERIFY(siblingsCompleted().contains(u"updated=1"_s));
    QCOMPARE(capturedMessageCount(u"prefetch_completed"_s), qsizetype{0});
    QCOMPARE(capturedMessageCount(u"prefetch_failed"_s), qsizetype{1});

    QVERIFY(setPlayState(&controller, Fooyin::Player::PlayState::Paused));
    QVERIFY(setPlayState(&controller, Fooyin::Player::PlayState::Playing, Fooyin::Player::PlayState::Paused));
    QTest::qWait(20);
    QCOMPARE(network.requested.size(), 1);

    foreground          = true;
    int triggerPrepared = 0;
    BandcampPlaybackPreparation triggerPlayback{&service, announced, {}, library.api, &controller, &gateway, handoff};
    connect(&triggerPlayback, &BandcampPlaybackPreparation::prepared, &triggerPlayback,
            [&](const QString&) { ++triggerPrepared; });
    triggerPlayback.start(nowMs);
    QTRY_COMPARE(triggerPrepared, 1);
    QCOMPARE(network.requested.size(), 2);
    QCOMPARE(library.writeCalls, 1);
}

void PrefetchControllerTests::gatewayWriteFailureWarnsOnce()
{
    LogCapture capture(u"fy.bandcamp.tracks.debug=true"_s);
    const qint64 nowMs = (QDateTime::currentMSecsSinceEpoch() / 1000) * 1000;
    FakeNetworkManager network;
    BandcampResolutionService service{&network};
    PrefetchLibrary library;
    Fooyin::Track announced = staleTrack(523, nowMs);
    announced.setId(961);
    library.residents = {announced};
    network.setResponder([nowMs](const QNetworkRequest&) {
        return FakeResponse{
            .body = albumPage(R"({"type":"album","id":40,"title":"Parent"})", {entry(523, nowMs + 10'800'000)})};
    });
    auto handoff = std::make_shared<BandcampTransportHandoff>();
    BandcampLibraryGateway gateway{library.api};
    BandcampSettings settings;
    BandcampPrefetchController controller{
        &service, &gateway, handoff, nullptr, [&settings]() { return settings; }, []() { return false; }, nullptr, 0};
    QVERIFY(setAutoTransitions(&controller, true));
    QVERIFY(setPlayState(&controller, Fooyin::Player::PlayState::Playing));
    QVERIFY(announce(&controller, upcoming(announced, 1)));
    QTRY_COMPARE(library.writeCalls, 1);
    library.finishWrite(0, Fooyin::WriteState::Completed, 1);
    QTRY_COMPARE(capturedWarningCount(u"track_commit_failed"_s), qsizetype{1});
    QCoreApplication::processEvents();
    QCOMPARE(capturedMessageCount(u"prefetch_failed"_s), qsizetype{0});
}

void PrefetchControllerTests::prefetchCooldownExpires()
{
    const qint64 nowMs = (QDateTime::currentMSecsSinceEpoch() / 1000) * 1000;
    FakeNetworkManager network;
    BandcampResolutionService service{&network};
    PrefetchLibrary library;
    Fooyin::Track announced = staleTrack(508, nowMs);
    network.setResponder([nowMs](const QNetworkRequest&) {
        return FakeResponse{
            .body = albumPage(R"({"type":"album","id":40,"title":"Parent"})", {entry(999, nowMs + 10'800'000)})};
    });
    auto handoff = std::make_shared<BandcampTransportHandoff>();
    BandcampLibraryGateway gateway{library.api};
    BandcampSettings settings;
    BandcampPrefetchController controller{
        &service, &gateway, handoff, nullptr, [&settings]() { return settings; }, []() { return false; },
        nullptr,  0,        20};
    int operationsFinished = 0;
    connect(&service, &BandcampResolutionService::operationFinished, &controller,
            [&](const BandcampOperationSummary&) { ++operationsFinished; });
    QVERIFY(setAutoTransitions(&controller, true));
    QVERIFY(setPlayState(&controller, Fooyin::Player::PlayState::Playing));
    QVERIFY(announce(&controller, upcoming(announced, 50)));
    QTRY_COMPARE(operationsFinished, 1);

    QTest::qWait(30);
    QVERIFY(setPlayState(&controller, Fooyin::Player::PlayState::Paused));
    QVERIFY(setPlayState(&controller, Fooyin::Player::PlayState::Playing, Fooyin::Player::PlayState::Paused));
    QTRY_COMPARE(network.requested.size(), 2);
    controller.shutdown();
}

void PrefetchControllerTests::debounceAndStartGatesCollapseSpeculativeStarts()
{
    const qint64 nowMs = (QDateTime::currentMSecsSinceEpoch() / 1000) * 1000;
    FakeNetworkManager network;
    BandcampResolutionService service{&network};
    PrefetchLibrary library;
    Fooyin::Track announced = staleTrack(505, nowMs);
    network.setResponder([](const QNetworkRequest&) { return FakeResponse{.holdDelivery = true}; });
    auto handoff = std::make_shared<BandcampTransportHandoff>();
    BandcampLibraryGateway gateway{library.api};
    BandcampSettings settings;
    bool operationRunning = false;
    BandcampPrefetchController controller{&service,
                                          &gateway,
                                          handoff,
                                          nullptr,
                                          [&settings]() { return settings; },
                                          [&operationRunning]() { return operationRunning; },
                                          nullptr,
                                          80};
    QVERIFY(setAutoTransitions(&controller, true));
    QVERIFY(setPlayState(&controller, Fooyin::Player::PlayState::Playing));

    settings.prefetchUpcomingReleases = false;
    QVERIFY(announce(&controller, upcoming(announced, 1)));
    QTest::qWait(100);
    QCOMPARE(network.requested.size(), 0);

    settings.prefetchUpcomingReleases = true;
    operationRunning                  = true;
    QVERIFY(announce(&controller, upcoming(announced, 2)));
    QTest::qWait(100);
    QCOMPARE(network.requested.size(), 0);

    operationRunning = false;
    QVERIFY(announce(&controller, upcoming(announced, 3)));
    settings.prefetchUpcomingReleases = false;
    QTest::qWait(100);
    QCOMPARE(network.requested.size(), 0);

    settings.prefetchUpcomingReleases = true;
    QVERIFY(announce(&controller, upcoming(announced, 4)));
    operationRunning = true;
    QTest::qWait(100);
    QCOMPARE(network.requested.size(), 0);

    operationRunning = false;
    QVERIFY(announce(&controller, upcoming(announced, 5)));
    QVERIFY(announce(&controller, upcoming(announced, 6)));
    QVERIFY(announce(&controller, upcoming(announced, 7)));
    QTRY_COMPARE(network.requested.size(), 1);
    controller.shutdown();
    QTRY_COMPARE(network.liveReplyCount(), qsizetype{0});
}

void PrefetchControllerTests::observedHostInvalidationsCancelImmediately_data()
{
    QTest::addColumn<int>("change");
    QTest::newRow("paused") << 0;
    QTest::newRow("stopped") << 1;
    QTest::newRow("absent") << 2;
    QTest::newRow("disabled-auto-transition") << 3;
}

void PrefetchControllerTests::observedHostInvalidationsCancelImmediately()
{
    QFETCH(int, change);
    const qint64 nowMs = (QDateTime::currentMSecsSinceEpoch() / 1000) * 1000;
    FakeNetworkManager network;
    BandcampResolutionService service{&network};
    PrefetchLibrary library;
    Fooyin::Track announced = staleTrack(506, nowMs);
    network.setResponder(
        [](const QNetworkRequest&) { return FakeResponse{.holdDelivery = true, .holdAfterAbort = true}; });
    auto handoff = std::make_shared<BandcampTransportHandoff>();
    BandcampLibraryGateway gateway{library.api};
    BandcampSettings settings;
    BandcampPrefetchController controller{
        &service, &gateway, handoff, nullptr, [&settings]() { return settings; }, []() { return false; }, nullptr, 0};
    QVERIFY(setAutoTransitions(&controller, true));
    QVERIFY(setPlayState(&controller, Fooyin::Player::PlayState::Playing));
    QVERIFY(announce(&controller, upcoming(announced, 1)));
    QTRY_COMPARE(network.requested.size(), 1);

    switch(change) {
        case 0:
            QVERIFY(setPlayState(&controller, Fooyin::Player::PlayState::Paused, Fooyin::Player::PlayState::Playing));
            break;
        case 1:
            QVERIFY(setPlayState(&controller, Fooyin::Player::PlayState::Stopped, Fooyin::Player::PlayState::Playing));
            break;
        case 2:
            QVERIFY(announce(&controller, upcoming(Fooyin::Track{}, 0)));
            break;
        case 3:
            QVERIFY(setAutoTransitions(&controller, false));
            break;
    }
    network.finishAbortedReplies();
    QTRY_COMPARE(network.liveReplyCount(), qsizetype{0});
    QVERIFY(!handoff->find(506, nowMs, 60'000));
    QCOMPARE(library.writeCalls, 0);
}

void PrefetchControllerTests::shutdownCancelsWorkAndPreservesHandoff()
{
    const qint64 nowMs = (QDateTime::currentMSecsSinceEpoch() / 1000) * 1000;
    FakeNetworkManager network;
    BandcampResolutionService service{&network};
    PrefetchLibrary library;
    Fooyin::Track announced = staleTrack(507, nowMs);
    network.setResponder(
        [](const QNetworkRequest&) { return FakeResponse{.holdDelivery = true, .holdAfterAbort = true}; });
    auto handoff = std::make_shared<BandcampTransportHandoff>();
    BandcampLibraryGateway gateway{library.api};
    BandcampSettings settings;
    BandcampPrefetchController controller{
        &service, &gateway, handoff, nullptr, [&settings]() { return settings; }, []() { return false; }, nullptr, 0};
    QVERIFY(setAutoTransitions(&controller, true));
    QVERIFY(setPlayState(&controller, Fooyin::Player::PlayState::Playing));
    QVERIFY(announce(&controller, upcoming(announced, 1)));
    QTRY_COMPARE(network.requested.size(), 1);
    BandcampTrack published;
    published.id        = 507;
    published.sourceUrl = AlbumUrl;
    published.streamUrl = stream(nowMs + 10'800'000);
    handoff->publish(
        {{published.id, published.sourceUrl, published.streamUrl, *bandcampStreamExpiryMs(published.streamUrl)}},
        nowMs);
    QVERIFY(handoff->find(507, nowMs, 60'000));
    controller.shutdown();
    QCOMPARE(handoff->find(507, nowMs, 60'000), std::optional<QString>{stream(nowMs + 10'800'000)});
    network.finishAbortedReplies();
    QTRY_COMPARE(network.liveReplyCount(), qsizetype{0});
    controller.shutdown();
}
} // namespace

int runPrefetchControllerTests(int argc, char** argv)
{
    PrefetchControllerTests tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "bandcampprefetchcontrollertests.moc"
