#include "bandcampfakenetwork.h"
#include "bandcamplogcapture.h"
#include "bandcamppageloads_p.h"
#include "bandcampreleaseresolver.h"
#include "bandcampresolutionservice.h"
#include "bandcamptestpages.h"
#include "bandcampurl.h"

#include <QEventLoop>
#include <QLoggingCategory>
#include <QPointer>
#include <QRunnable>
#include <QSemaphore>
#include <QThreadPool>
#include <QTimer>
#include <QtTest>

#include <algorithm>
#include <array>
#include <memory>

using namespace Qt::StringLiterals;
using namespace Fooyin::Bandcamp;
using namespace BandcampTestPages;

namespace {
const QString AlbumUrl{u"https://artist.bandcamp.com/album/parent"_s};
const QString TrackUrl{u"https://artist.bandcamp.com/track/selected"_s};
const QString StandaloneUrl{u"https://artist.bandcamp.com/track/solo"_s};
const QString SecondAlbumUrl{u"https://artist.bandcamp.com/album/second"_s};

const QByteArray AlbumDocument = albumPage(
    R"({"type":"album","id":40,"title":"Parent album","artist":"Parent artist","release_date":"2020-01-01","art_id":20})",
    {streamEntry(R"("id":7,"title":"Parent child title","artist":"Child artist","track_num":1,"duration":90)")});

const QByteArray MemberTrackDocument = tralbumPage(
    R"({"current":{"type":"track","id":7,"title":"Page title","artist":"Page artist","release_date":"2024-05-01","art_id":91,"album_id":40},"artist":"Fallback","album_url":"https://artist.bandcamp.com/album/parent","trackinfo":[{"id":7,"title":"Page title","artist":"Page artist","track_num":3,"duration":150,"file":{"mp3-128":"https://cdn.example.com/old-page.mp3?sig=old"}}]})");

const QByteArray StandaloneTrackDocument = tralbumPage(
    R"({"current":{"type":"track","id":9,"title":"Solo title","artist":"Solo artist","album_id":null,"art_id":92},"trackinfo":[{"id":9,"title":"Solo title","artist":"Solo artist","file":{"mp3-128":"https://cdn.example.com/solo.mp3?sig=solo"}}]})");

const QByteArray SecondAlbumDocument
    = albumPage(R"({"type":"album","id":41,"title":"Second album","artist":"Second artist"})",
                {streamEntry(R"("id":8,"title":"Second track","artist":"Second artist")")});

// One playable child plus one child with no stream locator at all.
const QByteArray IncompleteAlbum = albumPage(
    R"({"type":"album","id":40,"title":"Parent album","artist":"Parent artist","release_date":"2020-01-01"})",
    QList<QByteArray>{streamEntry(R"("id":7,"title":"Parent child","track_num":1)"),
                      QByteArray{R"({"id":8,"title":"Unavailable"})"}});

// Three declared children with two unplayable ones, so relaxed admission has members to discard.
const QByteArray MostlyUnplayableAlbum
    = albumPage(R"({"type":"album","id":40,"title":"Parent album","artist":"Parent artist"})",
                QList<QByteArray>{streamEntry(R"("id":7,"title":"Only playable","track_num":1)"),
                                  QByteArray{R"({"id":8,"title":"No stream"})"},
                                  QByteArray{R"({"id":9,"title":"No stream either"})"}});

// A dirty album title that only metadata refinement removes.
const QByteArray PrefixedTitleAlbum
    = albumPage(R"({"type":"album","id":40,"title":"Parent artist - Parent album","artist":"Parent artist"})",
                QList<QByteArray>{streamEntry(R"("id":7,"title":"Song","track_num":1)")});

// A dirty standalone track title that only metadata refinement removes.
const QByteArray PrefixedTitleStandaloneTrack = tralbumPage(
    R"({"current":{"type":"track","id":9,"title":"Solo artist - Solo title","artist":"Solo artist","album_id":null,"art_id":92},"trackinfo":[{"id":9,"title":"Solo artist - Solo title","artist":"Solo artist","file":{"mp3-128":"https://cdn.example.com/solo.mp3?sig=solo"}}]})");

// An album whose every declared child is discarded, so relaxed admission cannot publish it either.
const QByteArray AllChildrenDiscardedAlbum
    = albumPage(R"({"type":"album","id":41,"title":"Discarded album","artist":"Parent artist"})",
                QList<QByteArray>{QByteArray{R"({"id":8})"}, QByteArray{R"({"id":9})"}});

QByteArray discographyPage(const QByteArray& items, const QByteArray& navigation = {})
{
    QByteArray body = tralbumPage(R"({"url":"https://artist.bandcamp.com/music"})");
    body.replace("</html>", navigation + "<ol id=\"music-grid\">" + items + "</ol></html>");
    return body;
}

struct ServiceRun
{
    bool finished{false};
    BandcampOperationSummary summary;
    QList<BandcampScopeResult> results;
};

class TestResolutionService : public BandcampResolutionService
{
public:
    explicit TestResolutionService(QNetworkAccessManager* network)
        : BandcampResolutionService{network, nullptr, {.attemptPolicy = [this]() {
                                        return policy;
                                    }}}
    { }

    BandcampAttemptPolicy policy{DefaultAttemptTimeoutMs, DefaultAttemptsPerPage, 0};
};

template <typename Submit>
ServiceRun runSubmission(BandcampResolutionService& service, Submit submit)
{
    ServiceRun run;
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    timeout.start(7000);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    QObject::connect(&service, &BandcampResolutionService::scopeResolved, &loop,
                     [&run](const BandcampScopeResult& result) { run.results.append(result); });
    QObject::connect(&service, &BandcampResolutionService::operationFinished, &loop,
                     [&run, &loop](const BandcampOperationSummary& summary) {
                         run.finished = true;
                         run.summary  = summary;
                         loop.quit();
                     });
    const BandcampSubmission submitted = submit();
    if(std::holds_alternative<BandcampSubmissionRejected>(submitted)) {
        return run;
    }
    loop.exec();
    return run;
}

ServiceRun resolve(BandcampResolutionService& service, const QList<BandcampPageUrl>& pages,
                   OperationOptions options             = {},
                   BandcampAlbumAdmissionMode albumMode = BandcampAlbumAdmissionMode::Strict)
{
    return runSubmission(service, [&]() { return service.submitImport(pages, options, albumMode); });
}

ServiceRun resolveLookup(BandcampResolutionService& service, const QList<BandcampPageUrl>& pages,
                         OperationOptions options = {})
{
    return runSubmission(service, [&]() { return service.submitStreamLookup(pages, options); });
}

const ResolutionError* failureOf(const BandcampResolutionOutcome& outcome)
{
    const auto* failed = std::get_if<ResolutionFailure>(&outcome);
    return failed ? &failed->error : nullptr;
}

BandcampPageUrl page(const QString& url)
{
    return parseBandcampPageUrl(url);
}
} // namespace

class BandcampResolutionServiceTests : public QObject
{
    Q_OBJECT

private slots:
    void resolvesAlbumMemberAndStandaloneThroughOnePipeline()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest& request) {
            const QString path = request.url().path();
            if(path == u"/album/parent"_s) {
                return FakeResponse{.body = AlbumDocument};
            }
            if(path == u"/track/selected"_s) {
                return FakeResponse{.body = MemberTrackDocument};
            }
            if(path == u"/track/solo"_s) {
                return FakeResponse{.body = StandaloneTrackDocument};
            }
            return FakeResponse{.status = 404};
        });
        TestResolutionService service{&network};

        const ServiceRun run = resolve(service, {page(AlbumUrl), page(TrackUrl), page(AlbumUrl), page(StandaloneUrl)},
                                       OperationOptions{3});

        QVERIFY(run.finished);
        QCOMPARE(run.summary.requested, 4);
        QCOMPARE(run.summary.succeeded, 4);
        QCOMPARE(run.summary.failed, 0);
        QCOMPARE(run.results.size(), 4);
        QCOMPARE(run.results.at(0).page.url, AlbumUrl);
        QCOMPARE(run.results.at(1).page.url, TrackUrl);
        QCOMPARE(run.results.at(2).page.url, AlbumUrl);
        QCOMPARE(run.results.at(3).page.url, StandaloneUrl);

        const auto& album = std::get<BandcampAlbum>(
            std::get<ResolutionSuccess<BandcampResolvedData>>(run.results.at(0).outcome).value);
        QCOMPARE(album.metadata.title, u"Parent album"_s);
        QCOMPARE(album.tracks.size(), 1);

        const auto& member = std::get<BandcampResolvedTrack>(
            std::get<ResolutionSuccess<BandcampResolvedData>>(run.results.at(1).outcome).value);
        QCOMPARE(member.track.title, u"Parent child title"_s);
        QCOMPARE(member.track.streamUrl, u"https://cdn.example.com/track.mp3"_s);
        QVERIFY(member.album.has_value());
        QCOMPARE(member.album->title, u"Parent album"_s);
        QCOMPARE(member.track.sourceUrl, AlbumUrl);

        QVERIFY(std::holds_alternative<ResolutionSuccess<BandcampResolvedData>>(run.results.at(2).outcome));
        const auto& standalone = std::get<BandcampResolvedTrack>(
            std::get<ResolutionSuccess<BandcampResolvedData>>(run.results.at(3).outcome).value);
        QCOMPARE(standalone.track.title, u"Solo title"_s);
        QVERIFY(!standalone.album.has_value());
        QCOMPARE(standalone.track.sourceUrl, StandaloneUrl);
        QVERIFY(network.requested.size() >= 3 && network.requested.size() <= 4);
    }

    void successfulReleasesLogCompletionAndElapsedMetadata()
    {
        LogCapture logs{u"fy.bandcamp.resolve.info=true"_s};
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest& request) {
            if(request.url().path() == u"/album/parent"_s) {
                return FakeResponse{.body = AlbumDocument};
            }
            if(request.url().path() == u"/track/solo"_s) {
                return FakeResponse{.body = StandaloneTrackDocument};
            }
            return FakeResponse{.status = 404};
        });
        TestResolutionService service{&network};

        const ServiceRun run = resolve(service, {page(AlbumUrl), page(StandaloneUrl)});

        QVERIFY(run.finished);
        QCOMPARE(run.summary.succeeded, 2);
        QStringList completed;
        for(const CapturedLog& log : capturedLogs()) {
            if(log.category == u"fy.bandcamp.resolve"_s && log.message.contains(u"release_resolve_completed"_s)) {
                completed.append(log.message);
            }
        }
        QCOMPARE(completed.size(), 2);
        const auto album = std::find_if(completed.cbegin(), completed.cend(), [](const QString& line) {
            return line.startsWith(u"album=40 release_resolve_completed outcome=ok "_s);
        });
        QVERIFY(album != completed.cend());
        QVERIFY(album->contains(u"title=\"Parent album\""_s));
        QVERIFY(album->contains(u"artist=\"Parent artist\""_s));
        QVERIFY(album->contains(u"tracks=1"_s));
        QVERIFY(album->contains(u"releaseDate=2020-01-01"_s));
        QVERIFY(album->contains(u"url=https://artist.bandcamp.com/album/parent"_s));
        QVERIFY(album->contains(u"elapsedMs="_s));

        const auto track = std::find_if(completed.cbegin(), completed.cend(), [](const QString& line) {
            return line.startsWith(u"track=9 release_resolve_completed outcome=ok "_s);
        });
        QVERIFY(track != completed.cend());
        QVERIFY(track->contains(u"title=\"Solo title\""_s));
        QVERIFY(track->contains(u"artist=\"Solo artist\""_s));
        QVERIFY(track->contains(u"releaseDate=\"\""_s));
        QVERIFY(track->contains(u"url=https://artist.bandcamp.com/track/solo"_s));
        QVERIFY(track->contains(u"elapsedMs="_s));
    }

    void strictAlbumFailureLogsOneCauseWarningAndOneAlbumCloseout()
    {
        // The cause record names the offending child, the closeout names the scope, so one failed scope is one pair.
        LogCapture logs{u"fy.bandcamp.resolve.info=true\nfy.bandcamp.resolve.warning=true"_s};
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) { return FakeResponse{.body = IncompleteAlbum}; });
        TestResolutionService service{&network};

        const ServiceRun run = resolve(service, {page(AlbumUrl)});
        QVERIFY(run.finished);
        QCOMPARE(run.summary.failed, 1);

        QStringList warnings;
        QStringList closeouts;
        for(const auto& log : capturedLogs()) {
            if(log.category != u"fy.bandcamp.resolve"_s) {
                continue;
            }
            if(log.type == QtWarningMsg) {
                warnings.append(log.message);
            }
            else if(log.message.contains(u"release_resolve_completed"_s)) {
                closeouts.append(log.message);
            }
        }
        QCOMPARE(warnings.size(), 1);
        QCOMPARE(closeouts.size(), 1);
        // The cause keeps the child correlation and drops the URL, which the closeout owns.
        QCOMPARE(warnings.first(),
                 u"album=40 track=8 failed stage=admit code=required_field_missing field=track.streamUrl "
                 u"reason=\"required field is missing\""_s);
        // The closeout stays album-correlated and carries the scope URL and duration.
        QVERIFY(closeouts.first().startsWith(u"album=40 release_resolve_completed outcome=failed "_s));
        QVERIFY(closeouts.first().contains(u"code=required_field_missing "_s));
        QVERIFY(closeouts.first().contains(u"url=https://artist.bandcamp.com/album/parent elapsedMs="_s));
        QVERIFY(!closeouts.first().contains(u"track="_s));
    }

    void fetchFailureClosesTheScopeWithoutDuplicatingTheWarning()
    {
        // A page that never parses still closes its scope, while the fetch boundary keeps the only Warning.
        LogCapture logs{u"fy.bandcamp.resolve.info=true\nfy.bandcamp.resolve.warning=true"_s};
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) { return FakeResponse{.status = 404}; });
        TestResolutionService service{&network};

        const ServiceRun run = resolve(service, {page(AlbumUrl)});
        QVERIFY(run.finished);
        QCOMPARE(run.summary.failed, 1);

        QStringList warnings;
        QStringList closeouts;
        for(const auto& log : capturedLogs()) {
            if(log.category != u"fy.bandcamp.resolve"_s) {
                continue;
            }
            if(log.type == QtWarningMsg) {
                warnings.append(log.message);
            }
            else if(log.message.contains(u"release_resolve_completed"_s)) {
                closeouts.append(log.message);
            }
        }
        QCOMPARE(warnings.size(), 1);
        QCOMPARE(closeouts.size(), 1);
        // No entity ID is known yet, so the prefix leads with the URL and no `url=` field repeats it.
        QVERIFY(closeouts.first().startsWith(u"url=https://artist.bandcamp.com/album/parent "_s));
        QVERIFY(closeouts.first().contains(u"release_resolve_completed outcome=failed code=fetch_failed "_s));
        QVERIFY(!closeouts.first().contains(u" url="_s));
    }

    void standaloneTrackAdmittedLogUsesExactFields()
    {
        LogCapture logs{u"fy.bandcamp.tracks.debug=true"_s};
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) { return FakeResponse{.body = StandaloneTrackDocument}; });
        TestResolutionService service{&network};

        const ServiceRun run = resolve(service, {page(StandaloneUrl)});

        QVERIFY(run.finished);
        QCOMPARE(run.summary.succeeded, 1);
        QStringList admittedLines;
        for(const auto& log : capturedLogs()) {
            if(log.category == u"fy.bandcamp.tracks"_s && log.message.contains(u"admitted"_s)) {
                admittedLines.append(log.message);
            }
        }
        QCOMPARE(admittedLines,
                 QStringList{u"track=9 admitted title=\"Solo title\" artist=\"Solo artist\" durationMs=0"_s});
    }

    void serverErrorProducesOneOutcome()
    {
        LogCapture logs{u"fy.bandcamp.resolve.warning=true\nfy.trace.bandcamp.resolve.debug=true"_s};
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) { return FakeResponse{.status = 503}; });
        TestResolutionService service{&network};

        const ServiceRun run = resolve(service, {page(AlbumUrl)});

        QVERIFY(run.finished);
        QCOMPARE(run.summary.requested, 1);
        QCOMPARE(run.summary.failed, 1);
        QCOMPARE(run.results.size(), 1);
        const auto* failure = std::get_if<ResolutionFailure>(&run.results.first().outcome);
        QVERIFY(failure);
        QCOMPARE(failure->error.code, ResolutionErrorCode::FetchFailed);
        QCOMPARE(network.requested.size(), 2);
        const auto failedLines
            = std::count_if(capturedLogs().cbegin(), capturedLogs().cend(), [](const CapturedLog& log) {
                  return log.category == u"fy.bandcamp.resolve"_s && log.message.contains(u" failed "_s);
              });
        QCOMPARE(static_cast<int>(failedLines), 1);
        QVERIFY(std::any_of(capturedLogs().cbegin(), capturedLogs().cend(), [](const CapturedLog& log) {
            return log.category == u"fy.bandcamp.resolve"_s
                && log.message.startsWith(u"url=https://artist.bandcamp.com/album/parent failed "_s)
                && log.message.contains(u"stage=fetch"_s) && log.message.contains(u"code=fetch_failed"_s)
                && log.message.contains(u"httpStatus=503"_s);
        }));
        QVERIFY(std::any_of(capturedLogs().cbegin(), capturedLogs().cend(), [](const CapturedLog& log) {
            return log.category == u"fy.bandcamp.resolve"_s && log.message.contains(u" retry attempt="_s);
        }));
    }

    void transportFailureIsRetriedWithinBudget()
    {
        FakeNetworkManager network;
        int albumCalls{0};
        network.setResponder([&albumCalls](const QNetworkRequest&) {
            ++albumCalls;
            if(albumCalls == 1) {
                return FakeResponse{.status = 0, .error = QNetworkReply::RemoteHostClosedError};
            }
            return FakeResponse{.body = AlbumDocument};
        });
        TestResolutionService service{&network};
        OperationOptions options;
        service.policy.cooldownMs = 0;

        const ServiceRun run = resolve(service, {page(AlbumUrl)}, options);

        QVERIFY(run.finished);
        QCOMPARE(network.requested.size(), 2);
        QCOMPARE(run.summary.succeeded, 1);
        QCOMPARE(run.summary.failed, 0);
    }

    void transportFailureStopsAfterConfiguredRetries()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) {
            return FakeResponse{.status = 0, .error = QNetworkReply::RemoteHostClosedError};
        });
        TestResolutionService service{&network};
        OperationOptions options;
        service.policy.maxAttempts = 3;
        service.policy.cooldownMs  = 0;

        const ServiceRun run = resolve(service, {page(AlbumUrl)}, options);

        QVERIFY(run.finished);
        QCOMPARE(network.requested.size(), 3);
        QCOMPARE(run.summary.failed, 1);
        QCOMPARE(run.results.size(), 1);
        const auto* failure = std::get_if<ResolutionFailure>(&run.results.first().outcome);
        QVERIFY(failure);
        QCOMPARE(failure->error.code, ResolutionErrorCode::FetchFailed);
    }

    void zeroRetriesFailOnFirstTransportError()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) {
            return FakeResponse{.status = 0, .error = QNetworkReply::RemoteHostClosedError};
        });
        TestResolutionService service{&network};
        OperationOptions options;
        service.policy.maxAttempts = 1;

        const ServiceRun run = resolve(service, {page(AlbumUrl)}, options);

        QVERIFY(run.finished);
        QCOMPARE(network.requested.size(), 1);
        QCOMPARE(run.summary.failed, 1);
    }

    void nonRetriableHttpStatusesFailOnFirstAttempt()
    {
        const std::array statuses{400, 401, 403, 404, 405, 410, 414, 451};
        for(const int status : statuses) {
            FakeNetworkManager network;
            network.setResponder([status](const QNetworkRequest&) { return FakeResponse{.status = status}; });
            TestResolutionService service{&network};
            OperationOptions options;
            service.policy.maxAttempts = 3;
            service.policy.cooldownMs  = 0;

            const ServiceRun run = resolve(service, {page(AlbumUrl)}, options);

            QVERIFY(run.finished);
            QCOMPARE(network.requested.size(), 1);
            QCOMPARE(run.summary.failed, 1);
        }
    }

    void notFoundWithQtErrorCodeFailsOnFirstAttempt()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) {
            return FakeResponse{.status = 404, .error = QNetworkReply::ContentNotFoundError};
        });
        TestResolutionService service{&network};
        OperationOptions options;
        service.policy.maxAttempts = 3;
        service.policy.cooldownMs  = 0;

        const ServiceRun run = resolve(service, {page(AlbumUrl)}, options);

        QVERIFY(run.finished);
        QCOMPARE(network.requested.size(), 1);
        QCOMPARE(run.summary.failed, 1);
    }

    void transientHttpStatusesAreRetried()
    {
        const std::array statuses{408, 429, 503};
        for(const int status : statuses) {
            FakeNetworkManager network;
            network.setResponder([status](const QNetworkRequest&) { return FakeResponse{.status = status}; });
            TestResolutionService service{&network};
            OperationOptions options;
            service.policy.maxAttempts = 2;
            service.policy.cooldownMs  = 0;

            const ServiceRun run = resolve(service, {page(AlbumUrl)}, options);

            QVERIFY(run.finished);
            QCOMPARE(network.requested.size(), 2);
            QCOMPARE(run.summary.failed, 1);
        }
    }

    void deterministicFetchFailuresAreNotRetried()
    {
        FakeNetworkManager redirectNetwork;
        redirectNetwork.setResponder([](const QNetworkRequest&) {
            return FakeResponse{.status = 302, .redirectTarget = QUrl(u"http://artist.bandcamp.com/plain"_s)};
        });
        BandcampResolutionService redirectService{&redirectNetwork};
        OperationOptions options;

        const ServiceRun redirectRun = resolve(redirectService, {page(AlbumUrl)}, options);

        QVERIFY(redirectRun.finished);
        QCOMPARE(redirectNetwork.requested.size(), 1);
        QCOMPARE(redirectRun.summary.failed, 1);

        FakeNetworkManager oversizedNetwork;
        oversizedNetwork.setResponder([](const QNetworkRequest&) {
            return FakeResponse{.status = 200, .body = QByteArray(MaxPageBytes + 1, 'x')};
        });
        BandcampResolutionService oversizedService{&oversizedNetwork};

        const ServiceRun oversizedRun = resolve(oversizedService, {page(AlbumUrl)}, options);

        QVERIFY(oversizedRun.finished);
        QCOMPARE(oversizedNetwork.requested.size(), 1);
        QCOMPARE(oversizedRun.summary.failed, 1);
    }

    void notFoundListingIsNotRetried()
    {
        FakeNetworkManager network;
        int listingCalls{0};
        network.setResponder([&listingCalls](const QNetworkRequest& request) {
            if(request.url().path() == u"/music"_s) {
                ++listingCalls;
                return FakeResponse{.status = 404};
            }
            return FakeResponse{.status = 404};
        });
        TestResolutionService service{&network};
        OperationOptions options;
        service.policy.cooldownMs = 0;

        const ServiceRun run = resolve(service, {page(u"https://artist.bandcamp.com"_s)}, options);

        QVERIFY(run.finished);
        QCOMPARE(listingCalls, 1);
    }

    void transientDiscographyFailureIsRetried()
    {
        const QByteArray listing = discographyPage(R"(<li data-item-id="album-40"><a href="/album/parent"></a></li>)");
        FakeNetworkManager network;
        int listingCalls{0};
        network.setResponder([&listingCalls, &listing](const QNetworkRequest& request) {
            if(request.url().path() == u"/music"_s) {
                ++listingCalls;
                if(listingCalls == 1) {
                    return FakeResponse{.status = 0, .error = QNetworkReply::RemoteHostClosedError};
                }
                return FakeResponse{.body = listing};
            }
            if(request.url().path() == u"/album/parent"_s) {
                return FakeResponse{.body = AlbumDocument};
            }
            return FakeResponse{.status = 404};
        });
        TestResolutionService service{&network};
        OperationOptions options;
        service.policy.cooldownMs = 0;

        const ServiceRun run = resolve(service, {page(u"https://artist.bandcamp.com"_s)}, options);

        QVERIFY(run.finished);
        QCOMPARE(listingCalls, 2);
        QCOMPARE(run.summary.succeeded, 1);
        QCOMPARE(run.summary.failed, 0);
    }

    void hungAttemptIsRetriedWithinBudget()
    {
        FakeNetworkManager network;
        int albumCalls{0};
        network.setResponder([&albumCalls](const QNetworkRequest&) {
            ++albumCalls;
            if(albumCalls == 1) {
                return FakeResponse{.body = AlbumDocument, .holdDelivery = true};
            }
            return FakeResponse{.body = AlbumDocument};
        });
        TestResolutionService service{&network};
        OperationOptions options;
        service.policy.attemptTimeoutMs = MinAttemptTimeoutMs;
        service.policy.cooldownMs       = 0;

        const ServiceRun run = resolve(service, {page(AlbumUrl)}, options);

        QVERIFY(run.finished);
        QCOMPARE(network.requested.size(), 2);
        QCOMPARE(run.summary.succeeded, 1);
        QCOMPARE(run.summary.failed, 0);
    }

    void hungAttemptsEndInTimeoutAfterRetries()
    {
        FakeNetworkManager network;
        network.setResponder(
            [](const QNetworkRequest&) { return FakeResponse{.body = AlbumDocument, .holdDelivery = true}; });
        TestResolutionService service{&network};
        OperationOptions options;
        service.policy.attemptTimeoutMs = MinAttemptTimeoutMs;
        service.policy.maxAttempts      = 2;
        service.policy.cooldownMs       = 0;

        const ServiceRun run = resolve(service, {page(AlbumUrl)}, options);

        QVERIFY(run.finished);
        QCOMPARE(network.requested.size(), 2);
        QCOMPARE(run.summary.failed, 1);
        QCOMPARE(run.results.size(), 1);
        const auto* failure = std::get_if<ResolutionFailure>(&run.results.first().outcome);
        QVERIFY(failure);
        QCOMPARE(failure->error.code, ResolutionErrorCode::Timeout);
    }

    void finalTimeoutKeepsAbortedReplyOwnedUntilSettled()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) {
            return FakeResponse{.body = AlbumDocument, .holdDelivery = true, .holdAfterAbort = true};
        });
        TestResolutionService service{&network};
        OperationOptions options;
        service.policy.attemptTimeoutMs = 30;
        service.policy.maxAttempts      = 1;
        service.policy.cooldownMs       = 0;
        qsizetype liveAtTimeout         = -1;
        QObject::connect(&service, &BandcampResolutionService::scopeResolved, &service,
                         [&network, &liveAtTimeout](const BandcampScopeResult& result) {
                             if(std::holds_alternative<ResolutionFailure>(result.outcome) && liveAtTimeout < 0) {
                                 liveAtTimeout = network.liveReplyCount();
                             }
                         });

        const ServiceRun run = resolve(service, {page(AlbumUrl)}, options);

        QVERIFY(run.finished);
        QCOMPARE(run.summary.failed, 1);
        QCOMPARE(run.results.size(), 1);
        const auto* failure = std::get_if<ResolutionFailure>(&run.results.first().outcome);
        QVERIFY(failure);
        QCOMPARE(failure->error.code, ResolutionErrorCode::Timeout);
        QCOMPARE(network.requested.size(), 1);
        QCOMPARE(liveAtTimeout, 1);
        QCOMPARE(network.liveReplyCount(), 1);
        network.finishAbortedReplies();
        QTRY_COMPARE_WITH_TIMEOUT(network.liveReplyCount(), 0, 2000);
    }

    void hungRetryAttemptsEndInTimeoutWhileAbortedRepliesRemainOwned()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) {
            return FakeResponse{.body = AlbumDocument, .holdDelivery = true, .holdAfterAbort = true};
        });
        TestResolutionService service{&network};
        OperationOptions options;
        service.policy.attemptTimeoutMs = 30;
        service.policy.maxAttempts      = 2;
        service.policy.cooldownMs       = 0;

        const ServiceRun run = resolve(service, {page(AlbumUrl)}, options);

        QVERIFY(run.finished);
        QCOMPARE(run.summary.failed, 1);
        QCOMPARE(run.results.size(), 1);
        const auto* failure = std::get_if<ResolutionFailure>(&run.results.first().outcome);
        QVERIFY(failure);
        QCOMPARE(failure->error.code, ResolutionErrorCode::Timeout);
        QCOMPARE(network.requested.size(), 2);
        QCOMPARE(network.liveReplyCount(), 1);
        network.finishAbortedReplies();
        QTRY_COMPARE_WITH_TIMEOUT(network.liveReplyCount(), 0, 2000);
    }

    void hungListingRetryAttemptsEndInTimeoutWhileAbortedRepliesRemainOwned()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) {
            return FakeResponse{.body = discographyPage({}), .holdDelivery = true, .holdAfterAbort = true};
        });
        TestResolutionService service{&network};
        OperationOptions options;
        service.policy.attemptTimeoutMs = 30;
        service.policy.maxAttempts      = 2;
        service.policy.cooldownMs       = 0;

        const ServiceRun run = resolve(service, {page(u"https://artist.bandcamp.com/music"_s)}, options);

        QVERIFY(run.finished);
        QCOMPARE(run.summary.failed, 1);
        QCOMPARE(run.results.size(), 1);
        const auto* failure = std::get_if<ResolutionFailure>(&run.results.first().outcome);
        QVERIFY(failure);
        QCOMPARE(failure->error.code, ResolutionErrorCode::Timeout);
        QCOMPARE(network.requested.size(), 2);
        QCOMPARE(network.liveReplyCount(), 1);
        network.finishAbortedReplies();
        QTRY_COMPARE_WITH_TIMEOUT(network.liveReplyCount(), 0, 2000);
    }

    void cancellingDuringCooldownKeepsAbortedReplyOwnedUntilSettled()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) {
            return FakeResponse{.body = AlbumDocument, .holdDelivery = true, .holdAfterAbort = true};
        });
        TestResolutionService service{&network};
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        timeout.start(7000);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        bool finished       = false;
        qsizetype cancelled = 0;
        QObject::connect(&service, &BandcampResolutionService::scopeResolved, &loop, [&cancelled](const auto& result) {
            if(std::holds_alternative<ResolutionCancelled>(result.outcome)) {
                ++cancelled;
            }
        });
        BandcampOperationSummary summary;
        QObject::connect(&service, &BandcampResolutionService::operationFinished, &loop,
                         [&finished, &summary, &loop](const BandcampOperationSummary& value) {
                             finished = true;
                             summary  = value;
                             loop.quit();
                         });
        OperationOptions options;
        service.policy.attemptTimeoutMs = 30;
        service.policy.maxAttempts      = 2;
        service.policy.cooldownMs       = 500;
        const auto submission           = service.submitImport({page(AlbumUrl)}, options);
        QVERIFY(std::holds_alternative<BandcampOperationAccepted>(submission));
        const BandcampOperationId id = std::get<BandcampOperationAccepted>(submission).id;
        // Lands after the first attempt's 30 ms timeout and before the 500 ms cooldown ends.
        QTimer::singleShot(100, &service, [&service, id]() { service.cancel(id); });
        loop.exec();

        QVERIFY(finished);
        QCOMPARE(summary.cancelled, 1);
        QCOMPARE(cancelled, 1);
        QCOMPARE(network.requested.size(), 1);
        QCOMPARE(network.liveReplyCount(), 1);
        QTest::qWait(600);
        QCOMPARE(network.requested.size(), 1);
        QCOMPARE(network.liveReplyCount(), 1);
        network.finishAbortedReplies();
        QTRY_COMPARE_WITH_TIMEOUT(network.liveReplyCount(), 0, 2000);
    }

    void cancellingFromResultDoesNotFinishBeforeOrderedResults()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest& request) {
            if(request.url().path() == u"/album/parent"_s) {
                return FakeResponse{.body = AlbumDocument, .delayMs = 100};
            }
            return FakeResponse{.body = SecondAlbumDocument};
        });
        TestResolutionService service{&network};
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        timeout.start(5000);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        BandcampOperationId operationId = 0;
        int delivered                   = 0;
        int deliveredAtCompletion       = -1;
        BandcampOperationSummary summary;
        QObject::connect(&service, &BandcampResolutionService::scopeResolved, &loop,
                         [&service, &operationId, &delivered](const BandcampScopeResult&) {
                             if(++delivered == 1) {
                                 service.cancel(operationId);
                             }
                         });
        QObject::connect(
            &service, &BandcampResolutionService::operationFinished, &loop,
            [&loop, &summary, &delivered, &deliveredAtCompletion](const BandcampOperationSummary& completed) {
                summary               = completed;
                deliveredAtCompletion = delivered;
                loop.quit();
            });

        const auto submission = service.submitImport({page(AlbumUrl), page(SecondAlbumUrl)}, OperationOptions{2});
        QVERIFY(std::holds_alternative<BandcampOperationAccepted>(submission));
        operationId = std::get<BandcampOperationAccepted>(submission).id;
        loop.exec();

        QCOMPARE(deliveredAtCompletion, 2);
        QCOMPARE(summary.succeeded, 2);
        QCOMPARE(summary.failed, 0);
        QCOMPARE(summary.cancelled, 0);
    }

    void resolverCompletesAfterReentrantOutcomeCancellation()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) { return FakeResponse{.body = AlbumDocument}; });
        auto capacity = std::make_shared<BandcampWorkflowSlots>();
        BandcampPageLoads loads{&network, capacity, parseReleasePage, []() {
                                    return BandcampAttemptPolicy{};
                                }};
        BandcampReleaseResolver resolver{&loads,
                                         {{u"first"_s, page(AlbumUrl)},
                                          {u"second"_s, page(SecondAlbumUrl)},
                                          {u"third"_s, page(u"https://artist.bandcamp.com/album/third"_s)}},
                                         OperationOptions{1},
                                         BandcampResolutionPolicy{},
                                         capacity};

        QHash<QString, BandcampResolutionOutcome> outcomes;
        QStringList deliveredKeys;
        int completions                = 0;
        qsizetype outcomesAtCompletion = -1;
        bool insideFirstOutcome        = false;
        bool completedInsideOutcome    = false;
        QObject::connect(&resolver, &BandcampReleaseResolver::keyedOutcomeReady, &resolver,
                         [&](const QString& key, const BandcampResolutionOutcome& outcome) {
                             deliveredKeys.append(key);
                             outcomes.insert(key, outcome);
                             if(key == u"first"_s) {
                                 insideFirstOutcome = true;
                                 resolver.cancel();
                                 insideFirstOutcome = false;
                             }
                         });
        QObject::connect(&resolver, &BandcampReleaseResolver::completed, &resolver, [&]() {
            ++completions;
            outcomesAtCompletion   = deliveredKeys.size();
            completedInsideOutcome = insideFirstOutcome;
        });

        resolver.start();
        QTRY_COMPARE_WITH_TIMEOUT(completions, 1, 3000);
        QCOMPARE(outcomesAtCompletion, 3);
        QVERIFY(!completedInsideOutcome);
        QCOMPARE(deliveredKeys.size(), 3);
        QCOMPARE(outcomes.size(), 3);
        QCOMPARE(deliveredKeys.first(), u"first"_s);
        const auto first  = outcomes.constFind(u"first"_s);
        const auto second = outcomes.constFind(u"second"_s);
        const auto third  = outcomes.constFind(u"third"_s);
        QVERIFY(first != outcomes.cend());
        QVERIFY(second != outcomes.cend());
        QVERIFY(third != outcomes.cend());
        QVERIFY(std::holds_alternative<ResolutionSuccess<BandcampResolvedData>>(first.value()));
        QVERIFY(std::holds_alternative<ResolutionCancelled>(second.value()));
        QVERIFY(std::holds_alternative<ResolutionCancelled>(third.value()));
        QCOMPARE(resolver.completedOutcomeCount(), 3);
        QCOMPARE(network.requested.size(), 1);
    }

    void separateOperationsShareOverlappingPageRequests()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) { return FakeResponse{.body = AlbumDocument}; });
        TestResolutionService service{&network};
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        timeout.start(5000);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        int finished = 0;
        QObject::connect(&service, &BandcampResolutionService::operationFinished, &loop, [&finished, &loop]() {
            ++finished;
            if(finished == 2) {
                loop.quit();
            }
        });

        const auto first  = service.submitImport({page(AlbumUrl)});
        const auto second = service.submitImport({page(AlbumUrl)});
        QVERIFY(std::holds_alternative<BandcampOperationAccepted>(first));
        QVERIFY(std::holds_alternative<BandcampOperationAccepted>(second));
        loop.exec();

        QCOMPARE(finished, 2);
        QCOMPARE(network.requested.size(), 1);
    }

    void importModeSelectsAlbumAdmissionWhileLookupAlwaysRelaxes()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) { return FakeResponse{.body = IncompleteAlbum}; });
        TestResolutionService service{&network};

        const ServiceRun strict = resolve(service, {page(AlbumUrl)});
        QVERIFY(strict.finished);
        QCOMPARE(strict.summary.succeeded, 0);
        QCOMPARE(strict.summary.failed, 1);
        QCOMPARE(std::get<ResolutionFailure>(strict.results.front().outcome).error.code,
                 ResolutionErrorCode::RequiredFieldMissing);

        const ServiceRun relaxed = resolve(service, {page(AlbumUrl)}, {}, BandcampAlbumAdmissionMode::Relaxed);
        QVERIFY(relaxed.finished);
        QCOMPARE(relaxed.summary.succeeded, 1);
        const auto& relaxedAlbum = std::get<BandcampAlbum>(
            std::get<ResolutionSuccess<BandcampResolvedData>>(relaxed.results.front().outcome).value);
        QCOMPARE(relaxedAlbum.tracks.size(), qsizetype{1});
        QCOMPARE(relaxedAlbum.metadata.trackTotal, 2);

        // Lookup never depends on the import mode, so the same page resolves the same relaxed subset.
        const ServiceRun lookup = resolveLookup(service, {page(AlbumUrl)});
        QVERIFY(lookup.finished);
        QCOMPARE(lookup.summary.succeeded, 1);
        const auto& lookupAlbum = std::get<BandcampAlbum>(
            std::get<ResolutionSuccess<BandcampResolvedData>>(lookup.results.front().outcome).value);
        QCOMPARE(lookupAlbum.tracks.size(), qsizetype{1});
        QCOMPARE(lookupAlbum.tracks.first().id, relaxedAlbum.tracks.first().id);
        QCOMPARE(lookupAlbum.metadata.trackTotal, 2);
    }

    void importRefinesMetadataWhileLookupLeavesItAdmitted()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) { return FakeResponse{.body = PrefixedTitleAlbum}; });
        TestResolutionService service{&network};

        const ServiceRun imported = resolve(service, {page(AlbumUrl)}, {}, BandcampAlbumAdmissionMode::Relaxed);
        const ServiceRun lookedUp = resolveLookup(service, {page(AlbumUrl)});

        const auto& refined = std::get<BandcampAlbum>(
            std::get<ResolutionSuccess<BandcampResolvedData>>(imported.results.front().outcome).value);
        const auto& admitted = std::get<BandcampAlbum>(
            std::get<ResolutionSuccess<BandcampResolvedData>>(lookedUp.results.front().outcome).value);
        QCOMPARE(refined.metadata.title, u"Parent album"_s);
        QCOMPARE(admitted.metadata.title, u"Parent artist - Parent album"_s);
        QCOMPARE(admitted.tracks.first().id, refined.tracks.first().id);
        QCOMPARE(admitted.tracks.first().streamUrl, refined.tracks.first().streamUrl);
    }

    void importRefinesTrackPageMetadataWhileLookupLeavesItAdmitted()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) { return FakeResponse{.body = PrefixedTitleStandaloneTrack}; });
        TestResolutionService service{&network};

        const ServiceRun imported = resolve(service, {page(StandaloneUrl)}, {}, BandcampAlbumAdmissionMode::Relaxed);
        const ServiceRun lookedUp = resolveLookup(service, {page(StandaloneUrl)});
        QVERIFY(imported.finished);
        QVERIFY(lookedUp.finished);

        const auto& refined = std::get<BandcampResolvedTrack>(
            std::get<ResolutionSuccess<BandcampResolvedData>>(imported.results.front().outcome).value);
        const auto& admitted = std::get<BandcampResolvedTrack>(
            std::get<ResolutionSuccess<BandcampResolvedData>>(lookedUp.results.front().outcome).value);
        QCOMPARE(refined.track.title, u"Solo title"_s);
        QCOMPARE(admitted.track.title, u"Solo artist - Solo title"_s);
        // Refinement never changes admitted identity or transport, only the refined title.
        QCOMPARE(admitted.track.id, refined.track.id);
        QCOMPARE(admitted.track.streamUrl, refined.track.streamUrl);
        QCOMPARE(admitted.track.sourceUrl, refined.track.sourceUrl);
    }

    void concurrentStrictImportAndRelaxedLookupShareOneParsedPage()
    {
        FakeNetworkManager network;
        network.setResponder(
            [](const QNetworkRequest&) { return FakeResponse{.body = IncompleteAlbum, .holdDelivery = true}; });
        TestResolutionService service{&network};
        QList<BandcampScopeResult> results;
        QObject::connect(&service, &BandcampResolutionService::scopeResolved, &service,
                         [&results](const auto& result) { results.append(result); });

        const auto imported = service.submitImport({page(AlbumUrl)}, {}, BandcampAlbumAdmissionMode::Strict);
        const auto lookedUp = service.submitStreamLookup({page(AlbumUrl)});
        QVERIFY(std::holds_alternative<BandcampOperationAccepted>(imported));
        QVERIFY(std::holds_alternative<BandcampOperationAccepted>(lookedUp));
        QTRY_COMPARE(network.requested.size(), 1);
        network.releaseHeldResponses();
        QTRY_COMPARE(results.size(), 2);

        // Each operation applies its own policy to the same parsed candidates.
        int failures  = 0;
        int successes = 0;
        for(const auto& result : std::as_const(results)) {
            if(std::holds_alternative<ResolutionFailure>(result.outcome)) {
                ++failures;
            }
            else {
                ++successes;
                QCOMPARE(
                    std::get<BandcampAlbum>(std::get<ResolutionSuccess<BandcampResolvedData>>(result.outcome).value)
                        .tracks.size(),
                    qsizetype{1});
            }
        }
        QCOMPARE(failures, 1);
        QCOMPARE(successes, 1);
    }

    void cancellingOneSharedPageOperationLeavesTheOtherDelivered()
    {
        LogCapture logs{u"fy.trace.bandcamp.resolve.debug=true"_s};
        FakeNetworkManager network;
        network.setResponder(
            [](const QNetworkRequest&) { return FakeResponse{.body = IncompleteAlbum, .holdDelivery = true}; });
        TestResolutionService service{&network};
        QList<BandcampScopeResult> results;
        QObject::connect(&service, &BandcampResolutionService::scopeResolved, &service,
                         [&results](const auto& result) { results.append(result); });

        const auto imported = service.submitImport({page(AlbumUrl)}, {}, BandcampAlbumAdmissionMode::Strict);
        const auto lookedUp = service.submitStreamLookup({page(AlbumUrl)});
        QVERIFY(std::holds_alternative<BandcampOperationAccepted>(imported));
        QVERIFY(std::holds_alternative<BandcampOperationAccepted>(lookedUp));

        // Wait until both operations have subscribed to the one shared load before cancelling either.
        QTRY_VERIFY_WITH_TIMEOUT(std::any_of(capturedLogs().cbegin(), capturedLogs().cend(),
                                             [](const CapturedLog& log) {
                                                 return log.message.contains(u"page_load_joined"_s)
                                                     && log.message.contains(u"/album/parent"_s);
                                             }),
                                 3000);
        QCOMPARE(network.requested.size(), 1);

        // Cancelling the strict import withdraws only its own subscription: the shared load must stay live
        // for the relaxed lookup that is still waiting on the same parsed page.
        service.cancel(std::get<BandcampOperationAccepted>(imported).id);
        QCOMPARE(network.liveReplyCount(), 1);

        network.releaseHeldResponses();
        QTRY_COMPARE_WITH_TIMEOUT(results.size(), 2, 3000);

        int cancelled = 0;
        int admitted  = 0;
        for(const auto& result : std::as_const(results)) {
            if(std::holds_alternative<ResolutionCancelled>(result.outcome)) {
                ++cancelled;
            }
            else {
                QVERIFY(std::holds_alternative<ResolutionSuccess<BandcampResolvedData>>(result.outcome));
                ++admitted;
                const auto& album
                    = std::get<BandcampAlbum>(std::get<ResolutionSuccess<BandcampResolvedData>>(result.outcome).value);
                QCOMPARE(album.tracks.size(), qsizetype{1});
            }
        }
        QCOMPARE(cancelled, 1);
        QCOMPARE(admitted, 1);
        // Neither operation triggered a second fetch of the shared page.
        QCOMPARE(network.requested.size(), 1);
    }

    void relaxedDiscographyKeepsReleaseOutcomesIndependent()
    {
        const QByteArray listing = discographyPage(
            R"(<li data-item-id="album-40"><a href="/album/parent"></a></li><li data-item-id="album-41"><a href="/album/discarded"></a></li>)");

        FakeNetworkManager network;
        network.setResponder([&](const QNetworkRequest& request) {
            const QString path = request.url().path();
            if(path == u"/music"_s) {
                return FakeResponse{.body = listing};
            }
            if(path == u"/album/parent"_s) {
                return FakeResponse{.body = IncompleteAlbum};
            }
            if(path == u"/album/discarded"_s) {
                return FakeResponse{.body = AllChildrenDiscardedAlbum};
            }
            return FakeResponse{.status = 404};
        });
        TestResolutionService service{&network};

        const ServiceRun run
            = resolve(service, {page(u"https://artist.bandcamp.com/music"_s)}, {}, BandcampAlbumAdmissionMode::Relaxed);
        QVERIFY(run.finished);
        QCOMPARE(run.summary.requested, 2);
        // One discovered release publishes a relaxed subset while the other fails on its own merits.
        QCOMPARE(run.summary.succeeded, 1);
        QCOMPARE(run.summary.failed, 1);

        const BandcampScopeResult* published = nullptr;
        const BandcampScopeResult* discarded = nullptr;
        for(const auto& result : std::as_const(run.results)) {
            if(result.page.url.endsWith(u"/album/parent"_s)) {
                published = &result;
            }
            else if(result.page.url.endsWith(u"/album/discarded"_s)) {
                discarded = &result;
            }
        }
        QVERIFY(published);
        QVERIFY(discarded);

        QVERIFY(std::holds_alternative<ResolutionSuccess<BandcampResolvedData>>(published->outcome));
        const auto& album
            = std::get<BandcampAlbum>(std::get<ResolutionSuccess<BandcampResolvedData>>(published->outcome).value);
        QCOMPARE(album.tracks.size(), qsizetype{1});
        QCOMPARE(album.metadata.trackTotal, 2);

        const auto* error = failureOf(discarded->outcome);
        QVERIFY(error);
        QCOMPARE(error->code, ResolutionErrorCode::NoResolvableTracks);
        QCOMPARE(error->field, u"album.members"_s);
    }

    void relaxedLookupFailsExplicitlyForAlbumEdgeCases()
    {
        // Every declared child is discarded, so the release fails instead of publishing an empty album.
        {
            FakeNetworkManager network;
            network.setResponder([](const QNetworkRequest&) {
                return FakeResponse{.body = albumPage(R"json({"type":"album","id":40,"title":"Parent album"})json",
                                                      QList<QByteArray>{QByteArray{R"json({"id":7})json"},
                                                                        QByteArray{R"json({"id":8})json"}})};
            });
            TestResolutionService service{&network};
            const ServiceRun run = resolveLookup(service, {page(AlbumUrl)});
            QVERIFY(run.finished);
            QCOMPARE(run.summary.succeeded, 0);
            QCOMPARE(run.summary.failed, 1);
            const auto* error = failureOf(run.results.front().outcome);
            QVERIFY(error);
            QCOMPARE(error->code, ResolutionErrorCode::NoResolvableTracks);
            QCOMPARE(error->field, u"album.members"_s);
        }

        // Duplicate usable IDs are fatal in relaxed mode: admission cannot tell which member was meant.
        {
            FakeNetworkManager network;
            network.setResponder([](const QNetworkRequest&) {
                const QByteArray first  = streamEntry(R"json("id":7,"title":"Seven")json");
                const QByteArray second = streamEntry(R"json("id":7,"title":"Again")json");
                return FakeResponse{.body = albumPage(R"json({"type":"album","id":40,"title":"Parent album"})json",
                                                      QList<QByteArray>{first, second})};
            });
            TestResolutionService service{&network};
            const ServiceRun run = resolveLookup(service, {page(AlbumUrl)});
            QVERIFY(run.finished);
            QCOMPARE(run.summary.failed, 1);
            const auto* error = failureOf(run.results.front().outcome);
            QVERIFY(error);
            QCOMPARE(error->code, ResolutionErrorCode::RelationshipUnresolved);
            QCOMPARE(error->field, u"track.id"_s);
        }

        // A child without a required album-page title is omitted while its valid siblings are still admitted.
        {
            FakeNetworkManager network;
            network.setResponder([](const QNetworkRequest&) {
                const QByteArray untitled = QByteArray{R"json({"id":7})json"};
                const QByteArray titled   = streamEntry(R"json("id":8,"title":"Eight")json");
                return FakeResponse{.body = albumPage(R"json({"type":"album","id":40,"title":"Parent album"})json",
                                                      QList<QByteArray>{untitled, titled})};
            });
            TestResolutionService service{&network};
            const ServiceRun run = resolveLookup(service, {page(AlbumUrl)});
            QVERIFY(run.finished);
            QCOMPARE(run.summary.succeeded, 1);
            const auto& lookedUpAlbum = std::get<BandcampAlbum>(
                std::get<ResolutionSuccess<BandcampResolvedData>>(run.results.front().outcome).value);
            QCOMPARE(lookedUpAlbum.tracks.size(), qsizetype{1});
            QCOMPARE(lookedUpAlbum.tracks.first().id, qint64{8});
            QCOMPARE(lookedUpAlbum.metadata.trackTotal, 2);
        }
    }

    void relaxedDiscardLogsEachMemberAtDebugBesideAdmittedMembers()
    {
        // Discarded and admitted members share one category and level, so a Debug reader sees the whole chain.
        LogCapture logs{u"fy.bandcamp.resolve.info=true\nfy.bandcamp.resolve.warning=true\n"
                        u"fy.bandcamp.tracks.debug=true"_s};
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) { return FakeResponse{.body = MostlyUnplayableAlbum}; });
        TestResolutionService service{&network};

        const ServiceRun run = resolve(service, {page(AlbumUrl)}, {}, BandcampAlbumAdmissionMode::Relaxed);
        QVERIFY(run.finished);
        QCOMPARE(run.summary.succeeded, 1);

        QStringList memberEvents;
        int resolveWarnings = 0;
        QString completed;
        for(const auto& log : capturedLogs()) {
            if(log.message.contains(u" discarded "_s) || log.message.contains(u" admitted "_s)) {
                memberEvents.append(log.message);
                QCOMPARE(log.category, u"fy.bandcamp.tracks"_s);
                QCOMPARE(log.type, QtDebugMsg);
            }
            else if(log.category == u"fy.bandcamp.resolve"_s && log.type == QtWarningMsg) {
                ++resolveWarnings;
            }
            else if(log.message.contains(u"release_resolve_completed"_s)) {
                completed = log.message;
            }
        }
        // Discarded members read exactly like admitted ones, each naming its own failed field.
        QCOMPARE(memberEvents.size(), 3);
        QCOMPARE(memberEvents.at(0),
                 u"album=40 track=8 discarded field=track.streamUrl reason=\"required field is missing\""_s);
        QCOMPARE(memberEvents.at(1),
                 u"album=40 track=9 discarded field=track.streamUrl reason=\"required field is missing\""_s);
        QVERIFY(memberEvents.at(2).startsWith(u"album=40 track=7 admitted num=1 "_s));
        // A relaxed success is the requested outcome, so no release-level Warning duplicates the Info record.
        QCOMPARE(resolveWarnings, 0);
        QVERIFY(completed.contains(u"tracks=1 declaredTracks=3 discardedTracks=2"_s));
    }

    void sharedAlbumAndTrackKeepAdmissionIndependent()
    {
        LogCapture logs{u"fy.trace.bandcamp.resolve.debug=true"_s};
        FakeNetworkManager network;
        const QByteArray brokenAlbum
            = albumPage(R"({"type":"album","id":40,"title":"Parent album","artist":"Parent artist"})",
                        {streamEntry(R"("id":7,"title":"Selected")"), R"({"id":8,"title":"Unavailable"})"});
        network.setResponder([&](const QNetworkRequest& request) {
            return request.url().path() == u"/track/selected"_s
                     ? FakeResponse{.body = MemberTrackDocument}
                     : FakeResponse{.body = brokenAlbum, .holdDelivery = true};
        });
        TestResolutionService service{&network};
        QList<BandcampScopeResult> results;
        connect(&service, &BandcampResolutionService::scopeResolved, &service,
                [&results](const auto& result) { results.append(result); });
        const auto album = service.submitImport({page(AlbumUrl)});
        const auto track = service.submitImport({page(TrackUrl)});
        QVERIFY(std::holds_alternative<BandcampOperationAccepted>(album));
        QVERIFY(std::holds_alternative<BandcampOperationAccepted>(track));
        QTRY_COMPARE(network.requested.size(), 2);
        QTRY_VERIFY(std::any_of(capturedLogs().cbegin(), capturedLogs().cend(), [](const CapturedLog& log) {
            return log.message.contains(u"page_load_joined"_s) && log.message.contains(u"/album/parent"_s);
        }));
        QCOMPARE(network.requested.size(), 2);
        network.releaseHeldResponses();
        QTRY_COMPARE(results.size(), 2);
        for(const auto& result : std::as_const(results)) {
            if(result.page.kind == BandcampPageKind::Album) {
                QVERIFY(std::holds_alternative<ResolutionFailure>(result.outcome));
            }
            else {
                QVERIFY(std::holds_alternative<ResolutionSuccess<BandcampResolvedData>>(result.outcome));
            }
        }
        const auto again = service.submitImport({page(AlbumUrl)});
        QVERIFY(std::holds_alternative<BandcampOperationAccepted>(again));
        QTRY_COMPARE(network.requested.size(), 3);
        network.releaseHeldResponses();
        QTRY_COMPARE(results.size(), 3);
    }

    void sharedParentFailureRetainsEachTrackIdentity()
    {
        LogCapture logs{u"fy.trace.bandcamp.resolve.debug=true"_s};
        FakeNetworkManager network;
        QByteArray second = MemberTrackDocument;
        second.replace("&quot;id&quot;:7", "&quot;id&quot;:8");
        network.setResponder([&](const QNetworkRequest& request) {
            if(request.url().path() == u"/track/selected"_s) {
                return FakeResponse{.body = MemberTrackDocument};
            }
            if(request.url().path() == u"/track/other"_s) {
                return FakeResponse{.body = second};
            }
            return FakeResponse{.status = 404, .holdDelivery = true};
        });
        TestResolutionService service{&network};
        QList<BandcampScopeResult> results;
        connect(&service, &BandcampResolutionService::scopeResolved, &service,
                [&results](const auto& result) { results.append(result); });
        service.submitImport({page(TrackUrl), page(u"https://artist.bandcamp.com/track/other"_s)});
        QTRY_COMPARE(network.requested.size(), 3);
        QTRY_VERIFY(std::any_of(capturedLogs().cbegin(), capturedLogs().cend(), [](const CapturedLog& log) {
            return log.message.contains(u"page_load_joined"_s) && log.message.contains(u"/album/parent"_s);
        }));
        QCOMPARE(network.requested.size(), 3);
        network.releaseHeldResponses();
        QTRY_COMPARE(results.size(), 2);
        const auto first       = std::get<ResolutionFailure>(results.at(0).outcome).error;
        const auto secondError = std::get<ResolutionFailure>(results.at(1).outcome).error;
        QCOMPARE(first.code, ResolutionErrorCode::ParentUnavailable);
        QCOMPARE(secondError.code, ResolutionErrorCode::ParentUnavailable);
        QCOMPARE(first.trackId, 7);
        QCOMPARE(secondError.trackId, 8);
        QCOMPARE(std::count_if(capturedLogs().cbegin(), capturedLogs().cend(),
                               [](const CapturedLog& log) {
                                   return log.category == u"fy.bandcamp.resolve"_s
                                       && log.message.contains(u" failed "_s);
                               }),
                 1);
        service.submitImport({page(TrackUrl)});
        QTRY_COMPARE(network.requested.size(), 5);
        network.releaseHeldResponses();
        QTRY_COMPARE(results.size(), 3);
        QCOMPARE(std::get<ResolutionFailure>(results.last().outcome).error.trackId, 7);
    }

    void sharedTrackParseFailureLogsPageWithoutTrackIdentity()
    {
        LogCapture logs{u"fy.bandcamp.resolve.warning=true"_s};
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) {
            return FakeResponse{.body         = tralbumPage(R"({"current":{"type":"track","id":7},"trackinfo":null})"),
                                .holdDelivery = true};
        });
        TestResolutionService service{&network};
        QList<BandcampScopeResult> results;
        connect(&service, &BandcampResolutionService::scopeResolved, &service,
                [&results](const auto& result) { results.append(result); });
        service.submitImport({page(TrackUrl)});
        service.submitImport({page(TrackUrl)});
        QTRY_COMPARE(network.requested.size(), 1);
        network.releaseHeldResponses();
        QTRY_COMPARE(results.size(), 2);
        for(const auto& result : std::as_const(results)) {
            QCOMPARE(std::get<ResolutionFailure>(result.outcome).error.trackId, 7);
        }
        const auto records = capturedLogsSnapshot();
        const auto failure = std::find_if(records.cbegin(), records.cend(), [](const CapturedLog& log) {
            return log.category == u"fy.bandcamp.resolve"_s && log.message.contains(u" failed "_s);
        });
        QVERIFY(failure != records.cend());
        QVERIFY(failure->message.contains(TrackUrl));
        QVERIFY(!failure->message.contains(u"track=7"_s));
    }

    void parentLoadsAreNotRetainedAfterCompletion()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest& request) {
            return request.url().path().startsWith(u"/track/"_s) ? FakeResponse{.body = MemberTrackDocument}
                                                                 : FakeResponse{.body = AlbumDocument};
        });
        TestResolutionService service{&network};
        const auto first = resolve(service, {page(TrackUrl)});
        QVERIFY(first.finished);
        QCOMPARE(first.summary.succeeded, 1);
        const auto second = resolve(service, {page(u"https://artist.bandcamp.com/track/another"_s)});
        QVERIFY(second.finished);
        QCOMPARE(second.summary.succeeded, 1);
        QCOMPARE(network.requested.size(), 4);
        QCOMPARE(std::count_if(network.requested.cbegin(), network.requested.cend(),
                               [](const QUrl& url) { return url.path() == u"/album/parent"_s; }),
                 2);
    }

    void withdrawnLoadCannotDeliverIntoReplacement()
    {
        FakeNetworkManager network;
        int calls = 0;
        network.setResponder([&](const QNetworkRequest&) {
            ++calls;
            return FakeResponse{.body = AlbumDocument, .holdDelivery = true, .holdAfterAbort = calls == 1};
        });
        TestResolutionService service{&network};
        QList<BandcampScopeResult> results;
        connect(&service, &BandcampResolutionService::scopeResolved, &service,
                [&results](const auto& result) { results.append(result); });
        const auto first = std::get<BandcampOperationAccepted>(service.submitImport({page(AlbumUrl)})).id;
        const auto other = std::get<BandcampOperationAccepted>(service.submitImport({page(AlbumUrl)})).id;
        QTRY_COMPARE(network.requested.size(), 1);
        service.cancel(first);
        QCOMPARE(results.size(), 1);
        QVERIFY(std::holds_alternative<ResolutionCancelled>(results.first().outcome));
        QCOMPARE(network.liveReplyCount(), 1);
        service.cancel(other);
        QCOMPARE(results.size(), 2);
        QCOMPARE(network.liveReplyCount(), 1);
        const auto replacement = std::get<BandcampOperationAccepted>(service.submitImport({page(AlbumUrl)})).id;
        QTRY_COMPARE(network.requested.size(), 2);
        network.finishAbortedReplies();
        network.releaseHeldResponses();
        QTRY_COMPARE(results.size(), 3);
        QCOMPARE(results.last().operationId, replacement);
        QVERIFY(std::holds_alternative<ResolutionSuccess<BandcampResolvedData>>(results.last().outcome));
    }

    void drainingParseCannotDeliverIntoReplacement()
    {
        for(const bool failure : {false, true}) {
            FakeNetworkManager network;
            int calls = 0;
            network.setResponder([&](const QNetworkRequest&) {
                if(++calls == 1) {
                    return FakeResponse{.body = failure ? QByteArray{"invalid"} : AlbumDocument};
                }
                return FakeResponse{.body = AlbumDocument, .holdDelivery = true};
            });
            QSemaphore entered;
            QSemaphore release;
            struct ReleaseWorker
            {
                QSemaphore& release;
                ~ReleaseWorker()
                {
                    release.release();
                    QThreadPool::globalInstance()->waitForDone();
                }
            } releaseWorker{release};
            std::atomic_int parsed{0};
            BandcampResolutionServiceDependencies dependencies;
            dependencies.parseReleasePage = [&](const QByteArray& body, const QUrl& url, CorrelationContext context,
                                                const std::atomic_bool* stop) {
                auto outcome = parseReleasePage(body, url, std::move(context), stop);
                if(parsed.fetch_add(1) == 0) {
                    entered.release();
                    release.acquire();
                }
                return outcome;
            };
            BandcampResolutionService service{&network, nullptr, std::move(dependencies)};
            QList<BandcampScopeResult> results;
            connect(&service, &BandcampResolutionService::scopeResolved, &service,
                    [&results](const auto& result) { results.append(result); });
            const auto first = std::get<BandcampOperationAccepted>(service.submitImport({page(AlbumUrl)})).id;
            QTRY_VERIFY_WITH_TIMEOUT(entered.available() > 0, 3000);
            service.cancel(first);
            QCOMPARE(results.size(), 1);
            QVERIFY(std::holds_alternative<ResolutionCancelled>(results.first().outcome));
            const auto replacement = std::get<BandcampOperationAccepted>(service.submitImport({page(AlbumUrl)})).id;
            QTRY_COMPARE(network.requested.size(), 2);
            release.release();
            QVERIFY(QThreadPool::globalInstance()->waitForDone(3000));
            QCoreApplication::processEvents();
            QCOMPARE(results.size(), 1);
            network.releaseHeldResponses();
            QTRY_COMPARE(results.size(), 2);
            QCOMPARE(results.last().operationId, replacement);
            QVERIFY(std::holds_alternative<ResolutionSuccess<BandcampResolvedData>>(results.last().outcome));
        }
    }

    void fanoutRechecksCancellationAndAllowsNewLoad()
    {
        FakeNetworkManager network;
        network.setResponder(
            [](const QNetworkRequest&) { return FakeResponse{.body = AlbumDocument, .holdDelivery = true}; });
        TestResolutionService service{&network};
        QList<BandcampScopeResult> results;
        BandcampOperationId first       = 0;
        BandcampOperationId second      = 0;
        BandcampOperationId replacement = 0;
        connect(&service, &BandcampResolutionService::scopeResolved, &service, [&](const auto& result) {
            results.append(result);
            if(!replacement && std::holds_alternative<ResolutionSuccess<BandcampResolvedData>>(result.outcome)) {
                service.cancel(result.operationId == first ? second : first);
                replacement = std::get<BandcampOperationAccepted>(service.submitImport({page(AlbumUrl)})).id;
            }
        });
        first  = std::get<BandcampOperationAccepted>(service.submitImport({page(AlbumUrl)})).id;
        second = std::get<BandcampOperationAccepted>(service.submitImport({page(AlbumUrl)})).id;
        QTRY_COMPARE(network.requested.size(), 1);
        network.releaseHeldResponses();
        QTRY_VERIFY(replacement != 0);
        QTRY_COMPARE(network.requested.size(), 2);
        network.releaseHeldResponses();
        QTRY_COMPARE(results.size(), 3);
        QCOMPARE(std::count_if(
                     results.cbegin(), results.cend(),
                     [](const auto& result) { return std::holds_alternative<ResolutionCancelled>(result.outcome); }),
                 1);
    }

    void deletingServiceDuringSharedFailureFanoutIsSafe()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) { return FakeResponse{.status = 404, .holdDelivery = true}; });
        auto service = std::make_unique<BandcampResolutionService>(&network);
        int outcomes = 0;
        connect(service.get(), &BandcampResolutionService::scopeResolved, &network, [&](const auto&) {
            ++outcomes;
            service.reset();
        });
        service->submitImport({page(AlbumUrl)});
        service->submitImport({page(AlbumUrl)});
        QTRY_COMPARE(network.requested.size(), 1);
        network.releaseHeldResponses();
        QTRY_VERIFY(!service);
        QCoreApplication::processEvents();
        QCOMPARE(outcomes, 1);
    }

    void destroyedNetworkManagerDoesNotLeaveDanglingService()
    {
        auto network = std::make_unique<FakeNetworkManager>();
        TestResolutionService service{network.get()};
        service.policy.maxAttempts = 1;
        network.reset();
        const auto run = resolve(service, {page(AlbumUrl)});
        QVERIFY(run.finished);
        QCOMPARE(run.summary.failed, 1);
    }

    void retryWaitsForAbortedAttemptToSettle()
    {
        FakeNetworkManager network;
        int calls = 0;
        network.setResponder([&](const QNetworkRequest&) {
            if(++calls == 1) {
                return FakeResponse{.holdDelivery = true, .holdAfterAbort = true};
            }
            return FakeResponse{.body = AlbumDocument};
        });
        TestResolutionService service{&network};
        service.policy = {40, 2, 0};
        QList<BandcampScopeResult> results;
        connect(&service, &BandcampResolutionService::scopeResolved, &service,
                [&results](const auto& result) { results.append(result); });
        service.submitImport({page(AlbumUrl)});
        QTRY_COMPARE(network.requested.size(), 1);
        QTest::qWait(150);
        QCOMPARE(network.requested.size(), 1);
        QVERIFY(results.isEmpty());
        network.finishAbortedReplies();
        QTRY_COMPARE(network.requested.size(), 2);
        QTRY_COMPARE(results.size(), 1);
        QVERIFY(std::holds_alternative<ResolutionSuccess<BandcampResolvedData>>(results.first().outcome));
    }

    void abortedAttemptOccupiesCapacityUntilItSettles()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest& request) {
            return FakeResponse{.holdDelivery = true, .holdAfterAbort = request.url().path() == u"/album/parent"_s};
        });
        TestResolutionService service{&network};
        service.policy = {40, 2, 0};
        service.submitImport({page(AlbumUrl)});
        QTRY_COMPARE(network.requested.size(), 1);
        service.policy = {5000, 1, 0};
        QList<BandcampPageUrl> others;
        for(int i = 0; i < MaxParallelism; ++i) {
            others.append(page(QStringLiteral("https://artist.bandcamp.com/album/held-%1").arg(i)));
        }
        service.submitImport(others, OperationOptions{MaxParallelism});
        QTRY_COMPARE(network.requested.size(), MaxParallelism);
        QTest::qWait(150);
        QCOMPARE(network.requested.size(), MaxParallelism);
        QVERIFY(network.replies().first());
        network.replies().first()->finishAbort();
        QTRY_COMPARE(network.requested.size(), MaxParallelism + 1);
    }

    void stuckAbortEventuallyReleasesCapacity()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest& request) {
            return FakeResponse{.holdDelivery = true, .holdAfterAbort = request.url().path() == u"/album/parent"_s};
        });
        TestResolutionService service{&network};
        service.policy = {100, 1, 0};
        service.submitImport({page(AlbumUrl)});
        QTRY_COMPARE(network.requested.size(), 1);
        service.policy = {20000, 1, 0};
        QList<BandcampPageUrl> others;
        for(int i = 0; i < MaxParallelism; ++i) {
            others.append(page(QStringLiteral("https://artist.bandcamp.com/album/held-%1").arg(i)));
        }
        service.submitImport(others, OperationOptions{MaxParallelism});
        QTRY_COMPARE(network.requested.size(), MaxParallelism);
        QTest::qWait(300);
        QCOMPARE(network.requested.size(), MaxParallelism);
        QVERIFY(network.replies().first());
        QTRY_COMPARE_WITH_TIMEOUT(network.requested.size(), MaxParallelism + 1, ClientAbortSettlementTimeoutMs + 3000);
        QVERIFY(!network.replies().first());
        QTest::qWait(100);
        QCOMPARE(network.requested.size(), MaxParallelism + 1);
    }

    void parentLoadsDoNotDeadlockWhenScopesExceedCapacity()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest& request) {
            if(request.url().path().startsWith(u"/track/"_s)) {
                return FakeResponse{.body = MemberTrackDocument};
            }
            return FakeResponse{.body = AlbumDocument, .holdDelivery = true};
        });
        TestResolutionService service{&network};
        QList<BandcampPageUrl> pages;
        for(int i = 0; i < MaxParallelism * 2; ++i) {
            pages.append(page(QStringLiteral("https://artist.bandcamp.com/track/member-%1").arg(i)));
        }
        QList<BandcampScopeResult> results;
        connect(&service, &BandcampResolutionService::scopeResolved, &service,
                [&results](const auto& result) { results.append(result); });
        service.submitImport(pages.mid(0, MaxParallelism), OperationOptions{MaxParallelism});
        service.submitImport(pages.mid(MaxParallelism), OperationOptions{MaxParallelism});
        QTRY_COMPARE_WITH_TIMEOUT(network.requested.size(), MaxParallelism * 2 + 1, 5000);
        network.releaseHeldResponses();
        QTRY_COMPARE_WITH_TIMEOUT(results.size(), MaxParallelism * 2, 5000);
        for(const auto& result : std::as_const(results)) {
            QVERIFY(std::holds_alternative<ResolutionSuccess<BandcampResolvedData>>(result.outcome));
        }
    }

    void pageAttemptsAndWorkersShareCapacity()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) { return FakeResponse{.body = AlbumDocument}; });
        QSemaphore gate;
        struct ReleaseGate
        {
            QSemaphore& gate;
            ~ReleaseGate()
            {
                gate.release(MaxParallelism * 2);
                QThreadPool::globalInstance()->waitForDone();
            }
        } releaseGate{gate};
        BandcampResolutionServiceDependencies dependencies;
        dependencies.parseReleasePage = [&gate](const QByteArray& body, const QUrl& url, CorrelationContext context,
                                                const std::atomic_bool* stop) {
            gate.acquire();
            return parseReleasePage(body, url, std::move(context), stop);
        };
        BandcampResolutionService service{&network, nullptr, std::move(dependencies)};
        QList<BandcampPageUrl> pages;
        for(int i = 0; i < MaxParallelism + 1; ++i) {
            pages.append(page(QStringLiteral("https://artist.bandcamp.com/album/%1").arg(i)));
        }
        QList<BandcampScopeResult> results;
        connect(&service, &BandcampResolutionService::scopeResolved, &service,
                [&results](const auto& result) { results.append(result); });
        service.submitImport(pages.mid(0, MaxParallelism), OperationOptions{MaxParallelism});
        service.submitImport({pages.last()});
        QTRY_COMPARE(network.requested.size(), MaxParallelism);
        QTest::qWait(100);
        QCOMPARE(network.requested.size(), MaxParallelism);
        gate.release(MaxParallelism * 2);
        QTRY_COMPARE_WITH_TIMEOUT(results.size(), MaxParallelism + 1, 5000);
        QCOMPARE(network.requested.size(), MaxParallelism + 1);
    }

    void timedOutAdmissionRetainsCapacityAndUsesParentPolicy()
    {
        auto* pool = QThreadPool::globalInstance();
        QVERIFY(pool->waitForDone(3000));
        QSemaphore entered;
        QSemaphore release;
        struct RestorePool
        {
            QThreadPool* pool;
            int previousMax;
            QSemaphore& release;
            ~RestorePool()
            {
                release.release();
                pool->waitForDone();
                pool->setMaxThreadCount(previousMax);
            }
        } restorePool{pool, pool->maxThreadCount(), release};
        pool->setMaxThreadCount(1);

        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest& request) {
            if(request.url().path() == u"/track/selected"_s) {
                return FakeResponse{.body = MemberTrackDocument, .holdDelivery = true};
            }
            if(request.url().path() == u"/album/parent"_s) {
                return FakeResponse{.body = AlbumDocument};
            }
            return FakeResponse{.holdDelivery = true};
        });
        BandcampAttemptPolicy policy{3000, 1, 0};
        int policyQueries = 0;
        BandcampResolutionServiceDependencies dependencies;
        dependencies.attemptPolicy = [&]() {
            ++policyQueries;
            return policy;
        };
        dependencies.parseReleasePage
            = [&](const QByteArray& body, const QUrl& url, CorrelationContext context, const std::atomic_bool* stop) {
                  auto outcome = parseReleasePage(body, url, std::move(context), stop);
                  if(url.path() == u"/album/parent"_s) {
                      pool->start(QRunnable::create([&]() {
                          entered.release();
                          release.acquire();
                      }));
                  }
                  return outcome;
              };
        BandcampResolutionService service{&network, nullptr, std::move(dependencies)};
        QList<BandcampScopeResult> results;
        connect(&service, &BandcampResolutionService::scopeResolved, &service,
                [&results](const auto& result) { results.append(result); });
        service.submitImport({page(TrackUrl)});
        QTRY_COMPARE(network.requested.size(), 1);
        policy.attemptTimeoutMs = 300;
        network.releaseHeldResponses();
        QTRY_VERIFY_WITH_TIMEOUT(entered.available() > 0, 3000);
        QTRY_COMPARE_WITH_TIMEOUT(results.size(), 1, 1500);
        const auto error = std::get<ResolutionFailure>(results.first().outcome).error;
        QCOMPARE(error.code, ResolutionErrorCode::Timeout);
        QCOMPARE(error.stage, ResolutionStage::Refine);
        QCOMPARE(policyQueries, 2);

        policy.attemptTimeoutMs = 20000;
        QList<BandcampPageUrl> others;
        for(int i = 0; i < MaxParallelism; ++i) {
            others.append(page(QStringLiteral("https://artist.bandcamp.com/album/held-%1").arg(i)));
        }
        service.submitImport(others, OperationOptions{MaxParallelism});
        QTRY_COMPARE(network.requested.size(), MaxParallelism + 1);
        QTest::qWait(100);
        QCOMPARE(network.requested.size(), MaxParallelism + 1);
        release.release();
        QTRY_COMPARE(network.requested.size(), MaxParallelism + 2);
        QCOMPARE(results.size(), 1);
    }

    void parseTimeoutIsTerminalAndWorkerDrains()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest& request) {
            if(request.url().path() == u"/album/parent"_s) {
                return FakeResponse{.status = 302, .redirectTarget = QUrl{SecondAlbumUrl}};
            }
            return FakeResponse{.body = AlbumDocument};
        });
        QSemaphore entered;
        QSemaphore release;
        struct ReleaseWorker
        {
            QSemaphore& release;
            ~ReleaseWorker()
            {
                release.release();
                QThreadPool::globalInstance()->waitForDone();
            }
        } releaseWorker{release};
        BandcampResolutionServiceDependencies dependencies;
        dependencies.attemptPolicy = []() {
            return BandcampAttemptPolicy{200, 3, 0};
        };
        dependencies.parseReleasePage
            = [&](const QByteArray& body, const QUrl& url, CorrelationContext context, const std::atomic_bool* stop) {
                  entered.release();
                  release.acquire();
                  return parseReleasePage(body, url, std::move(context), stop);
              };
        BandcampResolutionService service{&network, nullptr, std::move(dependencies)};
        QList<BandcampScopeResult> results;
        connect(&service, &BandcampResolutionService::scopeResolved, &service,
                [&results](const auto& result) { results.append(result); });
        service.submitImport({page(AlbumUrl)});
        QTRY_VERIFY_WITH_TIMEOUT(entered.available() > 0, 3000);
        QTRY_COMPARE_WITH_TIMEOUT(results.size(), 1, 3000);
        const auto failure = std::get<ResolutionFailure>(results.first().outcome).error;
        QCOMPARE(failure.code, ResolutionErrorCode::Timeout);
        QCOMPARE(failure.stage, ResolutionStage::Parse);
        QCOMPARE(failure.resourceUrl, QUrl{SecondAlbumUrl});
        QCOMPARE(network.requested.size(), 2);
        release.release();
        QVERIFY(QThreadPool::globalInstance()->waitForDone(3000));
        QCoreApplication::processEvents();
        QCOMPARE(results.size(), 1);
    }

    void teardownDoesNotWaitForParsingWorker()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) { return FakeResponse{.body = AlbumDocument}; });
        QSemaphore entered;
        QSemaphore release;
        struct ReleaseWorker
        {
            QSemaphore& release;
            ~ReleaseWorker()
            {
                release.release();
                QThreadPool::globalInstance()->waitForDone();
            }
        } releaseWorker{release};
        BandcampResolutionServiceDependencies dependencies;
        dependencies.parseReleasePage
            = [&](const QByteArray& body, const QUrl& url, CorrelationContext context, const std::atomic_bool* stop) {
                  entered.release();
                  release.acquire();
                  return parseReleasePage(body, url, std::move(context), stop);
              };
        auto service = std::make_unique<BandcampResolutionService>(&network, nullptr, std::move(dependencies));
        int outcomes = 0;
        connect(service.get(), &BandcampResolutionService::scopeResolved, &network, [&]() { ++outcomes; });
        service->submitImport({page(AlbumUrl)});
        QTRY_VERIFY_WITH_TIMEOUT(entered.available() > 0, 3000);
        entered.acquire();
        QElapsedTimer elapsed;
        elapsed.start();
        service.reset();
        QVERIFY(elapsed.elapsed() < 500);
        release.release();
        QVERIFY(QThreadPool::globalInstance()->waitForDone(3000));
        QCoreApplication::processEvents();
        QCOMPARE(outcomes, 0);
    }

    void retryCooldownReleasesCapacity()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest& request) {
            return request.url().path() == u"/album/retry"_s
                     ? FakeResponse{.status = 503}
                     : FakeResponse{.body = AlbumDocument, .holdDelivery = true};
        });
        TestResolutionService service{&network};
        service.policy = {5000, 2, 2000};
        QList<BandcampPageUrl> first{page(u"https://artist.bandcamp.com/album/retry"_s)};
        for(int i = 0; i < MaxParallelism - 1; ++i) {
            first.append(page(QStringLiteral("https://artist.bandcamp.com/album/held-%1").arg(i)));
        }
        service.submitImport(first, OperationOptions{MaxParallelism});
        service.submitImport({page(SecondAlbumUrl)});
        QTRY_COMPARE_WITH_TIMEOUT(network.requested.size(), MaxParallelism + 1, 1500);
        QTest::qWait(2100);
        QCOMPARE(network.requested.size(), MaxParallelism + 1);
        network.releaseHeldResponses();
        QTRY_COMPARE_WITH_TIMEOUT(network.requested.size(), MaxParallelism + 2, 3000);
    }

    void runningLoadKeepsItsPolicySnapshot()
    {
        FakeNetworkManager network;
        int calls = 0;
        network.setResponder([&](const QNetworkRequest&) {
            if(++calls == 1) {
                return FakeResponse{.status = 503, .holdDelivery = true};
            }
            return FakeResponse{.body = AlbumDocument};
        });
        TestResolutionService service{&network};
        service.policy = {1000, 2, 0};
        QList<BandcampScopeResult> results;
        connect(&service, &BandcampResolutionService::scopeResolved, &service,
                [&results](const auto& result) { results.append(result); });
        service.submitImport({page(AlbumUrl)});
        QTRY_COMPARE(network.requested.size(), 1);
        service.policy.maxAttempts = 1;
        service.submitImport({page(AlbumUrl)});
        QTest::qWait(50);
        QCOMPARE(network.requested.size(), 1);
        network.releaseHeldResponses();
        QTRY_COMPARE(results.size(), 2);
        QCOMPARE(network.requested.size(), 2);
        for(const auto& result : std::as_const(results)) {
            QVERIFY(std::holds_alternative<ResolutionSuccess<BandcampResolvedData>>(result.outcome));
        }
    }

    void joiningLoadCannotIncreaseItsRetryBudget()
    {
        FakeNetworkManager network;
        int calls = 0;
        network.setResponder([&](const QNetworkRequest&) {
            ++calls;
            return calls <= 2 ? FakeResponse{.status = 503, .holdDelivery = calls == 1}
                              : FakeResponse{.body = AlbumDocument};
        });
        TestResolutionService service{&network};
        service.policy = {1000, 1, 0};
        QList<BandcampScopeResult> results;
        connect(&service, &BandcampResolutionService::scopeResolved, &service,
                [&results](const auto& result) { results.append(result); });
        service.submitImport({page(AlbumUrl)});
        QTRY_COMPARE(calls, 1);
        service.policy.maxAttempts = 2;
        service.submitImport({page(AlbumUrl)});
        QTest::qWait(50);
        network.releaseHeldResponses();
        QTRY_COMPARE(results.size(), 2);
        QCOMPARE(calls, 1);
        for(const auto& result : std::as_const(results)) {
            QVERIFY(std::holds_alternative<ResolutionFailure>(result.outcome));
        }
        service.submitImport({page(AlbumUrl)});
        QTRY_COMPARE(results.size(), 3);
        QCOMPARE(calls, 3);
        QVERIFY(std::holds_alternative<ResolutionSuccess<BandcampResolvedData>>(results.last().outcome));
    }

    void timedOutRetryDoesNotLogPreviousStatus()
    {
        for(const bool listing : {false, true}) {
            LogCapture logs{u"fy.bandcamp.resolve.warning=true"_s};
            FakeNetworkManager network;
            int calls = 0;
            network.setResponder([&](const QNetworkRequest&) {
                return ++calls == 1 ? FakeResponse{.status = 503} : FakeResponse{.holdDelivery = true};
            });
            TestResolutionService service{&network};
            service.policy = {150, 2, 0};
            const auto run = resolve(service, {page(listing ? u"https://artist.bandcamp.com/music"_s : AlbumUrl)});
            QVERIFY(run.finished);
            QCOMPARE(run.summary.failed, 1);
            QCOMPARE(calls, 2);
            const auto records = capturedLogsSnapshot();
            const auto failure = std::find_if(records.cbegin(), records.cend(), [](const CapturedLog& log) {
                return log.category == u"fy.bandcamp.resolve"_s && log.message.contains(u" failed "_s)
                    && log.message.contains(u"code=timeout"_s);
            });
            QVERIFY(failure != records.cend());
            QVERIFY(!failure->message.contains(u"httpStatus="_s));
        }
    }

    void retryAfterHonorsServerDelayAndMaximum()
    {
        for(const bool listing : {false, true}) {
            FakeNetworkManager network;
            int calls = 0;
            QElapsedTimer elapsed;
            qint64 retryAt = -1;
            network.setResponder([&](const QNetworkRequest&) {
                if(++calls == 1) {
                    return FakeResponse{.status = 503, .retryAfter = "1"};
                }
                retryAt = elapsed.elapsed();
                return listing ? FakeResponse{.body = discographyPage({})} : FakeResponse{.body = AlbumDocument};
            });
            TestResolutionService service{&network};
            elapsed.start();
            const auto run = resolve(service, {page(listing ? u"https://artist.bandcamp.com/music"_s : AlbumUrl)});
            QVERIFY(run.finished);
            QCOMPARE(calls, 2);
            QVERIFY(retryAt >= 1000);
        }
        for(const bool listing : {false, true}) {
            FakeNetworkManager network;
            network.setResponder(
                [](const QNetworkRequest&) { return FakeResponse{.status = 429, .retryAfter = "31"}; });
            TestResolutionService service{&network};
            const auto run = resolve(service, {page(listing ? u"https://artist.bandcamp.com/music"_s : AlbumUrl)});
            QVERIFY(run.finished);
            QCOMPARE(run.summary.failed, 1);
            QCOMPARE(network.requested.size(), 1);
        }
    }

    void pendingScopesStartTheirDeadlineOnlyWhenAdmitted()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest& request) {
            if(request.url().path() == u"/album/parent"_s) {
                return FakeResponse{.body = AlbumDocument, .delayMs = 1400};
            }
            return FakeResponse{.body = SecondAlbumDocument};
        });
        TestResolutionService service{&network};

        OperationOptions options{1};
        service.policy.attemptTimeoutMs = 1000;
        service.policy.maxAttempts      = 1;
        const ServiceRun run            = resolve(service, {page(AlbumUrl), page(SecondAlbumUrl)}, options);

        QVERIFY(run.finished);
        QCOMPARE(run.summary.requested, 2);
        QCOMPARE(run.summary.succeeded, 1);
        QCOMPARE(run.summary.failed, 1);
        QCOMPARE(run.results.size(), 2);
        QVERIFY(std::holds_alternative<ResolutionFailure>(run.results.at(0).outcome));
        QCOMPARE(std::get<ResolutionFailure>(run.results.at(0).outcome).error.code, ResolutionErrorCode::Timeout);
        QVERIFY(std::holds_alternative<ResolutionSuccess<BandcampResolvedData>>(run.results.at(1).outcome));
        QCOMPARE(network.requested.size(), 2);
    }

    void moreThan256UniqueImmediateFetchFailuresComplete()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) { return FakeResponse{.status = 503}; });
        TestResolutionService service{&network};
        QList<BandcampPageUrl> pages;
        for(int i = 0; i < 300; ++i) {
            pages.append(page(QStringLiteral("https://artist-%1.bandcamp.com/album/failure-%1").arg(i)));
        }

        OperationOptions options{8};
        service.policy.maxAttempts = 1;
        const ServiceRun run       = resolve(service, pages, options);
        QCOMPARE(run.summary.failed, 300);
        QCOMPARE(run.results.size(), 300);
        QCOMPARE(network.requested.size(), 300);
        for(const BandcampScopeResult& result : run.results) {
            const auto* failure = std::get_if<ResolutionFailure>(&result.outcome);
            QVERIFY(failure);
            QCOMPARE(failure->error.code, ResolutionErrorCode::FetchFailed);
        }
    }

    void deletingServiceFromFirstSuccessIsSafe()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) { return FakeResponse{.body = AlbumDocument}; });
        auto* service = new BandcampResolutionService{&network};
        QPointer<BandcampResolutionService> guard{service};
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        timeout.start(7000);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        int resolved = 0;
        bool success = false;
        QObject::connect(service, &BandcampResolutionService::scopeResolved, &loop,
                         [&service, &loop, &resolved, &success](const BandcampScopeResult& result) {
                             ++resolved;
                             success = std::holds_alternative<ResolutionSuccess<BandcampResolvedData>>(result.outcome);
                             delete service;
                             service = nullptr;
                             loop.quit();
                         });

        const BandcampSubmission submission = service->submitImport({page(AlbumUrl)});
        QVERIFY(std::holds_alternative<BandcampOperationAccepted>(submission));
        loop.exec();

        if(service) {
            delete service;
            service = nullptr;
        }
        QVERIFY(guard.isNull());
        QCOMPARE(resolved, 1);
        QVERIFY(success);
    }

    void deletingServiceFromDiscoveryFailureIsSafe()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest& request) {
            if(request.url().query().isEmpty()) {
                return FakeResponse{
                    .body = discographyPage(R"(<li data-item-id="album-40"><a href="/album/parent"></a></li>)",
                                            R"(<link rel="next" href="?page=2">)")};
            }
            return FakeResponse{.status = 404};
        });
        auto* service = new BandcampResolutionService{&network};
        QPointer<BandcampResolutionService> guard{service};
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        timeout.start(7000);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        int resolved = 0;
        bool failed  = false;
        QObject::connect(service, &BandcampResolutionService::scopeResolved, &loop,
                         [&service, &loop, &resolved, &failed](const BandcampScopeResult& result) {
                             ++resolved;
                             failed = result.page.kind == BandcampPageKind::Discography
                                   && std::holds_alternative<ResolutionFailure>(result.outcome);
                             delete service;
                             service = nullptr;
                             loop.quit();
                         });

        const BandcampSubmission submission = service->submitImport({page(u"https://artist.bandcamp.com/music"_s)});
        QVERIFY(std::holds_alternative<BandcampOperationAccepted>(submission));
        loop.exec();

        if(service) {
            delete service;
            service = nullptr;
        }
        QVERIFY(guard.isNull());
        QCOMPARE(resolved, 1);
        QVERIFY(failed);
        QCOMPARE(network.requested.size(), 2);
    }

    void deletingServiceFromActiveCancellationIsSafe()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) {
            return FakeResponse{.status = 200, .body = "pending", .holdDelivery = true, .holdAfterAbort = true};
        });
        auto* service = new BandcampResolutionService{&network};
        QPointer<BandcampResolutionService> guard{service};
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        timeout.start(7000);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        BandcampOperationId operationId = 0;
        bool cancelScheduled            = false;
        int resolved                    = 0;
        bool cancelled                  = false;
        QObject::connect(service, &BandcampResolutionService::scopeResolved, &loop,
                         [&service, &loop, &resolved, &cancelled](const BandcampScopeResult& result) {
                             ++resolved;
                             cancelled = std::holds_alternative<ResolutionCancelled>(result.outcome);
                             delete service;
                             service = nullptr;
                             loop.quit();
                         });
        QObject::connect(service, &BandcampResolutionService::progressChanged, &loop,
                         [&loop, &service, &operationId, &cancelScheduled](const BandcampOperationProgress& state) {
                             if(state.active == 0 || cancelScheduled) {
                                 return;
                             }
                             cancelScheduled = true;
                             QTimer::singleShot(10, &loop, [&service, &operationId]() {
                                 if(service) {
                                     service->cancel(operationId);
                                 }
                             });
                         });

        const BandcampSubmission submission = service->submitImport({page(AlbumUrl)}, OperationOptions{1});
        QVERIFY(std::holds_alternative<BandcampOperationAccepted>(submission));
        operationId = std::get<BandcampOperationAccepted>(submission).id;
        loop.exec();

        if(service) {
            delete service;
            service = nullptr;
        }
        QVERIFY(guard.isNull());
        QVERIFY(cancelScheduled);
        QCOMPARE(resolved, 1);
        QVERIFY(cancelled);
        QCOMPARE(network.requested.size(), 1);
    }

    void longListsAreAcceptedAndCancellationKeepsPhysicalRepliesOwned()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest& request) {
            if(request.url().path() == u"/album/second"_s) {
                return FakeResponse{.body = SecondAlbumDocument};
            }
            return FakeResponse{.holdDelivery = true, .holdAfterAbort = true};
        });
        TestResolutionService service{&network};
        QList<BandcampPageUrl> pages;
        for(int i = 0; i < 300; ++i) {
            pages.append(page(QStringLiteral("https://artist.bandcamp.com/album/release-%1").arg(i)));
        }

        ServiceRun run;
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        timeout.start(5000);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        QObject::connect(&service, &BandcampResolutionService::scopeResolved, &loop,
                         [&run](const BandcampScopeResult& result) { run.results.append(result); });
        QObject::connect(&service, &BandcampResolutionService::operationFinished, &loop,
                         [&run, &loop](const BandcampOperationSummary& summary) {
                             run.finished = true;
                             run.summary  = summary;
                             loop.quit();
                         });
        const auto submission = service.submitImport(pages, OperationOptions{8});
        QVERIFY(std::holds_alternative<BandcampOperationAccepted>(submission));
        const BandcampOperationId operationId = std::get<BandcampOperationAccepted>(submission).id;
        QPointer<BandcampReleaseResolver> resolverGuard{service.findChild<BandcampReleaseResolver*>()};
        QVERIFY(resolverGuard);
        QTimer::singleShot(1, &service, [&service, operationId]() { service.cancel(operationId); });
        loop.exec();

        QVERIFY(run.finished);
        QCOMPARE(run.summary.requested, 300);
        QCOMPARE(run.summary.cancelled, 300);
        QCOMPARE(run.results.size(), 300);
        QCOMPARE(network.requested.size(), 8);
        QVERIFY(network.liveReplyCount() > 0);

        const auto waiting = service.submitImport({page(SecondAlbumUrl)}, OperationOptions{1});
        QVERIFY(std::holds_alternative<BandcampOperationAccepted>(waiting));
        const BandcampOperationId waitingId = std::get<BandcampOperationAccepted>(waiting).id;
        bool waitingFinished                = false;
        BandcampOperationSummary waitingSummary;
        QEventLoop waitingLoop;
        QTimer waitingTimeout;
        waitingTimeout.setSingleShot(true);
        waitingTimeout.start(7000);
        QObject::connect(&waitingTimeout, &QTimer::timeout, &waitingLoop, &QEventLoop::quit);
        QObject::connect(
            &service, &BandcampResolutionService::operationFinished, &waitingLoop,
            [&waitingLoop, &waitingFinished, &waitingSummary, waitingId](const BandcampOperationSummary& summary) {
                if(summary.operationId == waitingId) {
                    waitingFinished = true;
                    waitingSummary  = summary;
                    waitingLoop.quit();
                }
            });
        QTest::qWait(20);
        QCOMPARE(network.requested.size(), 8);
        network.finishAbortedReplies();
        waitingLoop.exec();

        QVERIFY(waitingFinished);
        QCOMPARE(waitingSummary.succeeded, 1);
        QCOMPARE(network.requested.size(), 9);
        QTRY_VERIFY_WITH_TIMEOUT(resolverGuard.isNull(), 3000);
        QTRY_COMPARE_WITH_TIMEOUT(network.liveReplyCount(), 0, 2000);
    }

    void discoversArtistAndLabelListingsAndSortsEachCollectionIndependently()
    {
        const QByteArray firstListing = discographyPage(
            R"(<li data-item-id="album-40"><a href="/album/parent"></a></li>)", R"(<link rel="next" href="?page=2">)");
        const QByteArray secondListing
            = discographyPage(R"(<li data-item-id="album-41"><a href="/album/second"></a></li>)");
        const QByteArray labelListing
            = discographyPage(R"(<li data-item-id="album-42"><a href="/album/label"></a></li>)");
        const QByteArray datedParent = albumPage(
            R"({"type":"album","id":40,"title":"Parent album","artist":"Parent artist","release_date":"2020-01-01"})",
            {streamEntry(
                R"("id":7,"title":"Parent child title","artist":"Child artist","track_num":1,"duration":90)")});
        const QByteArray datedSecond = albumPage(
            R"({"type":"album","id":41,"title":"Second album","artist":"Second artist","release_date":"2018-01-01"})",
            {streamEntry(R"("id":8,"title":"Second track","artist":"Second artist")")});
        const QByteArray datedLabel = albumPage(
            R"({"type":"album","id":42,"title":"Label album","artist":"Label artist","release_date":"1990-01-01"})",
            {streamEntry(R"("id":10,"title":"Label track","artist":"Label artist")")});

        FakeNetworkManager network;
        network.setResponder([&](const QNetworkRequest& request) {
            if(request.url().host() == u"label.bandcamp.com"_s && request.url().path() == u"/music"_s) {
                return FakeResponse{.body = labelListing};
            }
            if(request.url().host() == u"artist.bandcamp.com"_s && request.url().path() == u"/music"_s) {
                return request.url().query() == u"page=2"_s ? FakeResponse{.body = secondListing}
                                                            : FakeResponse{.body = firstListing};
            }
            if(request.url().path() == u"/album/parent"_s) {
                return FakeResponse{.body = datedParent};
            }
            if(request.url().path() == u"/album/second"_s) {
                return FakeResponse{.body = datedSecond};
            }
            if(request.url().path() == u"/album/label"_s) {
                return FakeResponse{.body = datedLabel};
            }
            return FakeResponse{.status = 404};
        });
        TestResolutionService service{&network};
        OperationOptions options;
        options.parallelism      = 2;
        options.discographyOrder = BandcampDiscographyOrder::Ascending;

        const ServiceRun run = resolve(
            service, {page(u"https://artist.bandcamp.com"_s), page(u"https://label.bandcamp.com"_s)}, options);
        QVERIFY(run.finished);
        QCOMPARE(run.summary.requested, 3);
        QCOMPARE(run.summary.succeeded, 3);
        QCOMPARE(run.summary.failed, 0);
        QCOMPARE(run.results.size(), 3);
        QCOMPARE(run.results.at(0).page.url, u"https://artist.bandcamp.com/album/second"_s);
        QCOMPARE(run.results.at(1).page.url, u"https://artist.bandcamp.com/album/parent"_s);
        QCOMPARE(run.results.at(2).page.url, u"https://label.bandcamp.com/album/label"_s);
        QCOMPARE(network.requested.size(), 6);
        QCOMPARE(network.requested.at(0).path(), u"/music"_s);
        QCOMPARE(network.requested.at(1).query(), u"page=2"_s);
    }

    void discographyLogsSummaryAndCorrelatesListedReleaseFailures()
    {
        LogCapture logs{u"fy.bandcamp.resolve.info=true\nfy.bandcamp.resolve.warning=true\n"
                        "fy.trace.bandcamp.parser.debug=true"_s};
        const QByteArray listing = discographyPage(
            R"(<li data-item-id="album-40"><a href="/album/parent"></a></li><li data-item-id="album-41"><a href="/album/broken"></a></li>)");
        const QByteArray parent = albumPage(
            R"({"type":"album","id":40,"title":"Parent album","artist":"Parent artist","release_date":"2020-01-01"})",
            {streamEntry(
                R"("id":7,"title":"Parent child title","artist":"Parent artist","track_num":1,"duration":90)")});

        FakeNetworkManager network;
        network.setResponder([&](const QNetworkRequest& request) {
            if(request.url().path() == u"/music"_s) {
                return FakeResponse{.body = listing};
            }
            if(request.url().path() == u"/album/parent"_s) {
                return FakeResponse{.body = parent};
            }
            return FakeResponse{.status = 404, .error = QNetworkReply::ContentNotFoundError};
        });
        TestResolutionService service{&network};
        OperationOptions options;
        service.policy.maxAttempts = 1;
        service.policy.cooldownMs  = 0;

        const ServiceRun run = resolve(service, {page(u"https://artist.bandcamp.com/music"_s)}, options);

        QVERIFY(run.finished);
        QCOMPARE(run.summary.requested, 2);
        QCOMPARE(run.summary.succeeded, 1);
        QCOMPARE(run.summary.failed, 1);
        const auto& logged = capturedLogs();
        QVERIFY(std::any_of(logged.cbegin(), logged.cend(), [](const CapturedLog& log) {
            return log.category == u"fy.bandcamp.resolve"_s
                && log.message.startsWith(u"url=https://artist.bandcamp.com/music discography "_s)
                && log.message.contains(u"references=2 admitted=1 failed=1"_s);
        }));
        QVERIFY(std::any_of(logged.cbegin(), logged.cend(), [](const CapturedLog& log) {
            return log.category == u"fy.trace.bandcamp.parser"_s
                && log.message.startsWith(u"album=41 listing_reference ordinal=1 kind=album "_s)
                && log.message.contains(u"url=https://artist.bandcamp.com/album/broken"_s);
        }));
        QVERIFY(std::any_of(logged.cbegin(), logged.cend(), [](const CapturedLog& log) {
            return log.category == u"fy.bandcamp.resolve"_s
                && log.message.startsWith(u"url=https://artist.bandcamp.com/album/broken failed "_s);
        }));
    }

    void accumulatesMultipleListingPagesBeyondThePerPageValueLimit()
    {
        const BandcampPageUrl release = page(AlbumUrl);
        BandcampResolutionServiceDependencies dependencies;
        dependencies.parseReleasePage = [](const QByteArray&, const QUrl& url, CorrelationContext,
                                           const std::atomic_bool*) -> ReleaseParseOutcome {
            return ResolutionFailure{ResolutionError{ResolutionErrorCode::MalformedPage, ResolutionStage::Parse, url, 0,
                                                     QStringLiteral("fixture"),
                                                     QStringLiteral("synthetic release parse failure")}};
        };
        dependencies.parseDiscographyPage = [release](const QByteArray&, const QUrl& url, CorrelationContext,
                                                      const std::atomic_bool*) -> BandcampListingParseOutcome {
            BandcampListingBatch batch;
            batch.effectiveUrl = url;
            if(url.query().isEmpty()) {
                batch.references.reserve(MaxSourceRecords);
                for(qsizetype i = 0; i < MaxSourceRecords; ++i) {
                    batch.references.append({i, 40, release});
                }
                batch.continuation = BandcampListingContinuation{url.resolved(QUrl(u"?page=2"_s, QUrl::StrictMode))};
            }
            else {
                batch.references.append({0, 40, release});
            }
            return ResolutionSuccess<BandcampListingBatch>{std::move(batch)};
        };

        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) { return FakeResponse{.body = "listing"}; });
        BandcampResolutionService service{&network, nullptr, std::move(dependencies)};
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        timeout.start(20000);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        qsizetype delivered = 0;
        bool allFailed      = true;
        BandcampOperationSummary summary;
        bool finished = false;
        QObject::connect(&service, &BandcampResolutionService::scopeResolved, &loop,
                         [&delivered, &allFailed](const auto& result) {
                             ++delivered;
                             allFailed = allFailed && std::holds_alternative<ResolutionFailure>(result.outcome);
                         });
        QObject::connect(&service, &BandcampResolutionService::operationFinished, &loop,
                         [&summary, &finished, &loop](const BandcampOperationSummary& value) {
                             summary  = value;
                             finished = true;
                             loop.quit();
                         });
        const BandcampSubmission submission = service.submitImport({page(u"https://artist.bandcamp.com/music"_s)});
        if(!std::holds_alternative<BandcampOperationAccepted>(submission)) {
            QFAIL("large discography submission was rejected");
        }

        QLoggingCategory::setFilterRules(u"fy.bandcamp.*=false\nfy.trace.bandcamp.*=false"_s);
        loop.exec();
        QLoggingCategory::setFilterRules({});

        QVERIFY(finished);
        QCOMPARE(summary.requested, MaxSourceRecords + 1);
        QCOMPARE(summary.failed, MaxSourceRecords + 1);
        QCOMPARE(delivered, MaxSourceRecords + 1);
        QVERIFY(allFailed);
        QCOMPARE(network.requested.size(), 3);
        QCOMPARE(network.requested.at(0).path(), u"/music"_s);
        QCOMPARE(network.requested.at(1).query(), u"page=2"_s);
        QCOMPARE(network.requested.at(2).path(), u"/album/parent"_s);
    }

    void discoveryProgressIncludesReferencesBeforeContinuationFinishes()
    {
        const QByteArray firstListing = discographyPage(
            R"(<li data-item-id="album-40"><a href="/album/parent"></a></li><li data-item-id="album-41"><a href="/album/second"></a></li>)",
            R"(<link rel="next" href="?page=2">)");
        const QByteArray secondListing
            = discographyPage(R"(<li data-item-id="album-40"><a href="/album/parent"></a></li>)");
        FakeNetworkManager network;
        network.setResponder([&](const QNetworkRequest& request) {
            if(request.url().path() == u"/music"_s) {
                return request.url().query().isEmpty() ? FakeResponse{.body = firstListing}
                                                       : FakeResponse{.body = secondListing, .holdDelivery = true};
            }
            return FakeResponse{.body
                                = request.url().path() == u"/album/parent"_s ? AlbumDocument : SecondAlbumDocument};
        });
        TestResolutionService service{&network};
        QObject receiver;
        QList<BandcampOperationProgress> progress;
        QList<BandcampScopeResult> results;
        std::optional<BandcampOperationSummary> summary;
        QObject::connect(&service, &BandcampResolutionService::progressChanged, &receiver,
                         [&progress](const auto& value) { progress.append(value); });
        QObject::connect(&service, &BandcampResolutionService::scopeResolved, &receiver,
                         [&results](const auto& value) { results.append(value); });
        QObject::connect(&service, &BandcampResolutionService::operationFinished, &receiver,
                         [&summary](const auto& value) { summary = value; });

        QVERIFY(std::holds_alternative<BandcampOperationAccepted>(
            service.submitImport({page(u"https://artist.bandcamp.com/music"_s)})));
        QTRY_COMPARE_WITH_TIMEOUT(network.requested.size(), 2, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(std::any_of(progress.cbegin(), progress.cend(),
                                             [](const auto& value) {
                                                 return value.phase == BandcampOperationPhase::Discovering
                                                     && value.requested == 2;
                                             }),
                                 3000);
        QVERIFY(results.isEmpty());
        QVERIFY(!summary);

        network.releaseHeldResponses();
        QTRY_VERIFY_WITH_TIMEOUT(summary.has_value(), 3000);
        QCOMPARE(summary->requested, 3);
        QCOMPARE(summary->succeeded, 3);
        QCOMPARE(results.size(), 3);
        QCOMPARE(results.at(0).page.url, AlbumUrl);
        QCOMPARE(results.at(1).page.url, SecondAlbumUrl);
        QCOMPARE(results.at(2).page.url, AlbumUrl);
        QCOMPARE(network.requested.size(), 4);
    }

    void repeatedListingContinuationFailsCollectionWithoutResolvingPartialEntries()
    {
        const QByteArray firstListing = discographyPage(
            R"(<li data-item-id="album-40"><a href="/album/parent"></a></li>)", R"(<link rel="next" href="?page=2">)");
        const QByteArray repeatedListing = discographyPage(
            R"(<li data-item-id="album-41"><a href="/album/second"></a></li>)", R"(<link rel="next" href="?page=2">)");
        FakeNetworkManager network;
        network.setResponder([&](const QNetworkRequest& request) {
            if(request.url().path() == u"/music"_s) {
                return request.url().query() == u"page=2"_s ? FakeResponse{.body = repeatedListing}
                                                            : FakeResponse{.body = firstListing};
            }
            return FakeResponse{.body = AlbumDocument};
        });
        TestResolutionService service{&network};

        const ServiceRun run = resolve(service, {page(u"https://artist.bandcamp.com/music"_s)});
        QVERIFY(run.finished);
        QCOMPARE(run.summary.requested, 1);
        QCOMPARE(run.summary.succeeded, 0);
        QCOMPARE(run.summary.failed, 1);
        QCOMPARE(run.results.size(), 1);
        QCOMPARE(run.results.first().page.kind, BandcampPageKind::Discography);
        QVERIFY(std::holds_alternative<ResolutionFailure>(run.results.first().outcome));
        QCOMPARE(network.requested.size(), 2);
    }

    void failedContinuationKeepsIndependentSharedReleaseOnly()
    {
        const QByteArray listing = discographyPage(
            R"(<li data-item-id="album-40"><a href="/album/parent"></a></li><li data-item-id="album-41"><a href="/album/second"></a></li>)",
            R"(<link rel="next" href="?page=2">)");
        FakeNetworkManager network;
        network.setResponder([&](const QNetworkRequest& request) {
            if(request.url().path() == u"/music"_s) {
                return request.url().query().isEmpty() ? FakeResponse{.body = listing} : FakeResponse{.status = 500};
            }
            return FakeResponse{.body = AlbumDocument};
        });
        TestResolutionService service{&network};

        const ServiceRun run = resolve(service, {page(u"https://artist.bandcamp.com/music"_s), page(AlbumUrl)});
        QVERIFY(run.finished);
        QCOMPARE(run.summary.requested, 2);
        QCOMPARE(run.summary.failed, 1);
        QCOMPARE(run.summary.succeeded, 1);
        QCOMPARE(run.results.size(), 2);
        QVERIFY(std::holds_alternative<ResolutionFailure>(run.results.at(0).outcome));
        QCOMPARE(run.results.at(1).page.url, AlbumUrl);
        QVERIFY(std::holds_alternative<ResolutionSuccess<BandcampResolvedData>>(run.results.at(1).outcome));
        QCOMPARE(network.requested.size(), 4);
        QCOMPARE(network.requested.last().path(), u"/album/parent"_s);
        QVERIFY(std::none_of(network.requested.cbegin(), network.requested.cend(),
                             [](const QUrl& url) { return url.path() == u"/album/second"_s; }));
    }

    void malformedDiscoveryDoesNotSuppressIndependentInputs()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest& request) {
            if(request.url().path() == u"/music"_s) {
                return FakeResponse{.body = discographyPage(R"(<li><a href="/album/parent"></a></li>)")};
            }
            if(request.url().path() == u"/album/parent"_s) {
                return FakeResponse{.body = AlbumDocument};
            }
            return FakeResponse{.status = 404};
        });
        TestResolutionService service{&network};

        const ServiceRun run = resolve(service, {page(u"https://artist.bandcamp.com/music"_s), page(AlbumUrl)});
        QVERIFY(run.finished);
        QCOMPARE(run.summary.requested, 2);
        QCOMPARE(run.summary.succeeded, 1);
        QCOMPARE(run.summary.failed, 1);
        QCOMPARE(run.results.size(), 2);
        QCOMPARE(run.results.at(0).page.kind, BandcampPageKind::Discography);
        QCOMPARE(run.results.at(1).page.url, AlbumUrl);
        QVERIFY(std::holds_alternative<ResolutionSuccess<BandcampResolvedData>>(run.results.at(1).outcome));
        QCOMPARE(network.requested.size(), 2);
    }

    void listingCancellationReportsPromptlyAndRetainsReplyUntilSettlement()
    {
        FakeNetworkManager network;
        network.setResponder(
            [](const QNetworkRequest&) { return FakeResponse{.holdDelivery = true, .holdAfterAbort = true}; });
        TestResolutionService service{&network};
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        timeout.start(5000);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        bool finished       = false;
        qsizetype cancelled = 0;
        QObject::connect(&service, &BandcampResolutionService::scopeResolved, &loop, [&cancelled](const auto& result) {
            if(std::holds_alternative<ResolutionCancelled>(result.outcome)) {
                ++cancelled;
            }
        });
        BandcampOperationSummary summary;
        QObject::connect(&service, &BandcampResolutionService::operationFinished, &loop,
                         [&finished, &summary, &loop](const BandcampOperationSummary& value) {
                             finished = true;
                             summary  = value;
                             loop.quit();
                         });
        const auto submission = service.submitImport({page(u"https://artist.bandcamp.com/music"_s)});
        QVERIFY(std::holds_alternative<BandcampOperationAccepted>(submission));
        const BandcampOperationId id = std::get<BandcampOperationAccepted>(submission).id;
        QTimer::singleShot(10, &service, [&service, id]() { service.cancel(id); });
        loop.exec();

        QVERIFY(finished);
        QCOMPARE(summary.cancelled, 1);
        QCOMPARE(cancelled, 1);
        QCOMPARE(network.requested.size(), 1);
        QCOMPARE(network.liveReplyCount(), 1);
        auto* listingResolver = service.findChild<BandcampListingResolver*>();
        QVERIFY(listingResolver);
        QPointer<BandcampListingResolver> listingGuard{listingResolver};
        QPointer<QObject> operationGuard{listingResolver->parent()};
        network.finishAbortedReplies();
        QTRY_COMPARE_WITH_TIMEOUT(network.liveReplyCount(), 0, 2000);
        QTRY_VERIFY_WITH_TIMEOUT(listingGuard.isNull(), 2000);
        QTRY_VERIFY_WITH_TIMEOUT(operationGuard.isNull(), 2000);

        network.setResponder([](const QNetworkRequest&) { return FakeResponse{.body = AlbumDocument}; });
        const ServiceRun next = resolve(service, {page(AlbumUrl)});
        QVERIFY(next.finished);
        QCOMPARE(next.summary.succeeded, 1);
        QCOMPARE(next.summary.failed, 0);
        QCOMPARE(network.requested.size(), 2);
    }

    void resolverProgressPrecedesOrderedPublicationAndCountsDeduplicatedWork()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest& request) {
            if(request.url().path() == u"/album/parent"_s) {
                return FakeResponse{.body = AlbumDocument, .delayMs = 250};
            }
            return FakeResponse{.body = SecondAlbumDocument};
        });
        TestResolutionService service{&network};
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        timeout.start(5000);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);

        QList<BandcampScopeResult> results;
        QList<BandcampOperationProgress> progressValues;
        bool sawOrderedWait = false;
        bool finished       = false;
        BandcampOperationSummary summary;
        BandcampOperationId id = 0;
        QObject::connect(&service, &BandcampResolutionService::scopeResolved, &loop,
                         [&results](const BandcampScopeResult& result) { results.append(result); });
        QObject::connect(&service, &BandcampResolutionService::progressChanged, &loop,
                         [&progressValues, &results, &sawOrderedWait, &id](const BandcampOperationProgress& value) {
                             if(value.operationId != id) {
                                 return;
                             }
                             progressValues.append(value);
                             if(value.phase == BandcampOperationPhase::Resolving && value.totalWork == 2
                                && value.completedWork == 1 && results.isEmpty()) {
                                 sawOrderedWait = true;
                             }
                         });
        QObject::connect(&service, &BandcampResolutionService::operationFinished, &loop,
                         [&finished, &summary, &loop, &id](const BandcampOperationSummary& value) {
                             if(value.operationId == id) {
                                 summary  = value;
                                 finished = true;
                                 loop.quit();
                             }
                         });

        const auto submission
            = service.submitImport({page(AlbumUrl), page(AlbumUrl), page(SecondAlbumUrl)}, OperationOptions{2});
        QVERIFY(std::holds_alternative<BandcampOperationAccepted>(submission));
        id = std::get<BandcampOperationAccepted>(submission).id;
        loop.exec();

        QVERIFY(finished);
        QVERIFY(sawOrderedWait);
        QCOMPARE(summary.requested, 3);
        QCOMPARE(results.size(), 3);
        QVERIFY(!progressValues.isEmpty());
        QCOMPARE(progressValues.first().phase, BandcampOperationPhase::Resolving);
        QCOMPARE(progressValues.first().totalWork, 2);
        QCOMPARE(progressValues.last().phase, BandcampOperationPhase::Finished);
        QCOMPARE(progressValues.last().totalWork, 2);
        QCOMPARE(progressValues.last().completedWork, 2);
        qsizetype previousCompleted = 0;
        for(const BandcampOperationProgress& value : std::as_const(progressValues)) {
            QVERIFY(value.completedWork >= previousCompleted);
            QVERIFY(value.completedWork <= value.totalWork);
            previousCompleted = value.completedWork;
        }
    }

    void cancellingFromImmediateProgressKeepsOutcomeStableAndDeliversOnce()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) { return FakeResponse{.body = AlbumDocument}; });
        TestResolutionService service{&network};
        QList<BandcampPageUrl> pages;
        for(int i = 0; i < 300; ++i) {
            pages.append(page(QStringLiteral("https://artist-%1.bandcamp.com/album/parent").arg(i)));
        }

        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        timeout.start(7000);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);

        QList<BandcampScopeResult> results;
        QList<BandcampOperationProgress> progressValues;
        bool cancelledFromProgress           = false;
        bool firstProgressHadNoOrderedResult = false;
        bool finished                        = false;
        BandcampOperationSummary summary;
        BandcampOperationId id = 0;
        QObject::connect(&service, &BandcampResolutionService::scopeResolved, &loop,
                         [&results](const BandcampScopeResult& result) { results.append(result); });
        QObject::connect(&service, &BandcampResolutionService::progressChanged, &loop,
                         [&service, &progressValues, &results, &cancelledFromProgress, &firstProgressHadNoOrderedResult,
                          &id](const BandcampOperationProgress& value) {
                             if(value.operationId != id) {
                                 return;
                             }
                             progressValues.append(value);
                             if(!cancelledFromProgress && value.phase == BandcampOperationPhase::Resolving
                                && value.completedWork == 1) {
                                 firstProgressHadNoOrderedResult = results.isEmpty();
                                 cancelledFromProgress           = true;
                                 service.cancel(id);
                             }
                         });
        QObject::connect(&service, &BandcampResolutionService::operationFinished, &loop,
                         [&finished, &summary, &loop, &id](const BandcampOperationSummary& value) {
                             if(value.operationId == id) {
                                 finished = true;
                                 summary  = value;
                                 loop.quit();
                             }
                         });

        const auto submission = service.submitImport(pages, OperationOptions{1});
        QVERIFY(std::holds_alternative<BandcampOperationAccepted>(submission));
        id = std::get<BandcampOperationAccepted>(submission).id;
        loop.exec();

        QVERIFY(finished);
        QVERIFY(cancelledFromProgress);
        QVERIFY(firstProgressHadNoOrderedResult);
        QCOMPARE(summary.requested, 300);
        QCOMPARE(summary.succeeded, 1);
        QCOMPARE(summary.failed, 0);
        QCOMPARE(summary.cancelled, 299);
        QCOMPARE(results.size(), 300);
        for(qsizetype i = 0; i < results.size(); ++i) {
            QCOMPARE(results.at(i).ordinal, i);
            if(i == 0) {
                QVERIFY(std::holds_alternative<ResolutionSuccess<BandcampResolvedData>>(results.at(i).outcome));
            }
            else {
                QVERIFY(std::holds_alternative<ResolutionCancelled>(results.at(i).outcome));
            }
        }
        QCOMPARE(progressValues.last().completedWork, 300);
        QCOMPARE(progressValues.last().totalWork, 300);
    }

    void deletingServiceFromImmediateProgressIsSafe()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) { return FakeResponse{.body = AlbumDocument}; });
        auto* service = new BandcampResolutionService{&network};
        QPointer<BandcampResolutionService> guard{service};
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        timeout.start(5000);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);

        bool deleted           = false;
        BandcampOperationId id = 0;
        QObject::connect(service, &BandcampResolutionService::progressChanged, &loop,
                         [&service, &loop, &deleted, &id](const BandcampOperationProgress& progress) {
                             if(progress.operationId == id && progress.completedWork > 0) {
                                 delete service;
                                 service = nullptr;
                                 deleted = true;
                                 loop.quit();
                             }
                         });

        const auto submission = service->submitImport({page(AlbumUrl)});
        QVERIFY(std::holds_alternative<BandcampOperationAccepted>(submission));
        id = std::get<BandcampOperationAccepted>(submission).id;
        loop.exec();

        QVERIFY(deleted);
        QVERIFY(guard.isNull());
    }

    void discoveryAndZeroWorkHaveExplicitProgressPhases()
    {
        FakeNetworkManager network;
        network.setResponder(
            [](const QNetworkRequest&) { return FakeResponse{.body = discographyPage({}), .delayMs = 30}; });
        TestResolutionService service{&network};
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        timeout.start(5000);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);

        QList<BandcampOperationProgress> progressValues;
        QList<BandcampScopeResult> results;
        bool finished = false;
        BandcampOperationSummary summary;
        BandcampOperationId id = 0;
        QObject::connect(&service, &BandcampResolutionService::progressChanged, &loop,
                         [&progressValues, &id](const BandcampOperationProgress& value) {
                             if(value.operationId == id) {
                                 progressValues.append(value);
                             }
                         });
        QObject::connect(&service, &BandcampResolutionService::scopeResolved, &loop,
                         [&results](const BandcampScopeResult& result) { results.append(result); });
        QObject::connect(&service, &BandcampResolutionService::operationFinished, &loop,
                         [&finished, &summary, &loop, &id](const BandcampOperationSummary& value) {
                             if(value.operationId == id) {
                                 summary  = value;
                                 finished = true;
                                 loop.quit();
                             }
                         });

        const auto submission = service.submitImport({page(u"https://artist.bandcamp.com/music"_s)});
        QVERIFY(std::holds_alternative<BandcampOperationAccepted>(submission));
        id = std::get<BandcampOperationAccepted>(submission).id;
        loop.exec();

        QVERIFY(finished);
        QCOMPARE(summary.requested, 1);
        QCOMPARE(summary.failed, 1);
        QCOMPARE(results.size(), 1);
        QVERIFY(std::holds_alternative<ResolutionFailure>(results.first().outcome));
        QVERIFY(!progressValues.isEmpty());
        QCOMPARE(progressValues.first().phase, BandcampOperationPhase::Discovering);
        QCOMPARE(progressValues.first().totalWork, 0);
        QCOMPARE(progressValues.last().phase, BandcampOperationPhase::Finished);
        QCOMPARE(progressValues.last().totalWork, 0);
        QCOMPARE(progressValues.last().completedWork, 0);
    }
};

int runServiceTests(int argc, char** argv)
{
    BandcampResolutionServiceTests tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "bandcampresolutionservicetests.moc"
