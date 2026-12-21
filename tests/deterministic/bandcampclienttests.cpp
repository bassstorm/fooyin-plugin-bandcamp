#include "bandcampclient.h"

#include "bandcampfakenetwork.h"
#include "bandcamplogcapture.h"
#include "bandcamplogging.h"
#include "bandcampparser.h"
#include "bandcampsettings.h"

#include <QDateTime>
#include <QEventLoop>
#include <QLocale>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTimeZone>
#include <QTimer>
#include <QtTest>

#include <algorithm>
#include <memory>
#include <optional>
#include <stdexcept>

using namespace Qt::StringLiterals;
using namespace Fooyin::Bandcamp;

namespace {
const QUrl AlbumUrl{u"https://artist.bandcamp.com/album/record?token=SECRET#fragment"_s};

struct Fetched
{
    BandcampClient::RequestId id{0};
    std::optional<BandcampFetchOutcome> response;
};

// Runs a fetch and spins the event loop until it calls back. The response stays
// empty on timeout.
Fetched fetchAndWait(BandcampClient& client, const QUrl& url, CorrelationContext context = {})
{
    Fetched fetched;
    QEventLoop loop;
    QTimer guard;
    guard.setSingleShot(true);
    guard.start(5000);
    QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);

    fetched.id = client.fetch(
        url,
        [&fetched, &loop](BandcampFetchOutcome response) {
            fetched.response = std::move(response);
            loop.quit();
        },
        std::move(context));
    loop.exec();
    return fetched;
}

QStringList traceLines(const QString& event)
{
    QStringList lines;
    for(const CapturedLog& log : capturedLogs()) {
        if(log.category == u"fy.trace.bandcamp.fetch"_s && log.message.contains(event)) {
            lines.append(log.message);
        }
    }
    return lines;
}
} // namespace

class ClientTests : public QObject
{
    Q_OBJECT

private slots:
    void successReturnsBody()
    {
        FakeNetworkManager network;
        network.setResponder(
            [](const QNetworkRequest&) { return FakeResponse{.status = 200, .body = "<html>ok</html>"}; });
        BandcampClient client{&network};

        const Fetched fetched = fetchAndWait(client, AlbumUrl);
        QVERIFY(fetched.response.has_value());
        QVERIFY(std::holds_alternative<ResolutionSuccess<BandcampFetchResponse>>(*fetched.response));
        const auto& response = std::get<ResolutionSuccess<BandcampFetchResponse>>(*fetched.response).value;
        QCOMPARE(response.status, 200);
        QCOMPARE(response.body, QByteArray("<html>ok</html>"));
        QCOMPARE(network.requested.size(), 1);
        QCOMPARE(network.requested.first(), AlbumUrl);
    }

    void httpErrorIsReported()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) { return FakeResponse{.status = 404}; });
        BandcampClient client{&network};

        const Fetched fetched = fetchAndWait(client, AlbumUrl);
        QVERIFY(fetched.response.has_value());
        const auto* failure = std::get_if<BandcampFetchFailure>(&*fetched.response);
        QVERIFY(failure);
        QCOMPARE(failure->error.code, ResolutionErrorCode::FetchFailed);
        QCOMPARE(failure->error.field, u"httpStatus"_s);
        QCOMPARE(failure->error.reason, u"HTTP 404"_s);
    }

    void transportErrorIsReported()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) {
            return FakeResponse{
                .status = 0, .error = QNetworkReply::ConnectionRefusedError, .errorText = u"connection refused"_s};
        });
        BandcampClient client{&network};

        const Fetched fetched = fetchAndWait(client, AlbumUrl);
        QVERIFY(fetched.response.has_value());
        const auto* failure = std::get_if<BandcampFetchFailure>(&*fetched.response);
        QVERIFY(failure);
        QCOMPARE(failure->error.code, ResolutionErrorCode::FetchFailed);
        QCOMPARE(failure->error.reason, u"no HTTP response received"_s);
    }

    void retryAfterIsValidated()
    {
        FakeNetworkManager network;
        QByteArray header = "2";
        network.setResponder(
            [&header](const QNetworkRequest&) { return FakeResponse{.status = 429, .retryAfter = header}; });
        BandcampClient client{&network};
        auto failure = [&]() {
            const auto response = fetchAndWait(client, AlbumUrl);
            return std::get<BandcampFetchFailure>(*response.response);
        };
        QCOMPARE(failure().retryAfterMs, std::optional<qint64>{2000});
        header = "1.5";
        QVERIFY(!failure().retryAfterMs);
        header = "-1";
        QVERIFY(!failure().retryAfterMs);
        header = "999999999999999999999999999";
        QVERIFY(failure().retryAfterMs.value() > 30000);
        header = QLocale::c()
                     .toString(QDateTime::currentDateTimeUtc().addSecs(5),
                               QStringLiteral("ddd, dd MMM yyyy HH:mm:ss 'GMT'"))
                     .toLatin1();
        const auto dateDelay = failure().retryAfterMs;
        QVERIFY(dateDelay);
        QVERIFY(*dateDelay >= 1000 && *dateDelay <= 5000);
        header = QLocale::c()
                     .toString(QDateTime::currentDateTimeUtc().addSecs(5),
                               QStringLiteral("dddd, dd-MMM-yy HH:mm:ss 'GMT'"))
                     .toLatin1();
        const auto obsoleteDelay = failure().retryAfterMs;
        QVERIFY(obsoleteDelay);
        QVERIFY(*obsoleteDelay >= 1000 && *obsoleteDelay <= 5000);
        for(const QByteArray& date :
            {QByteArray{"Sun, 06 Nov 1994 08:49:37 GMT"}, QByteArray{"Sunday, 06-Nov-94 08:49:37 GMT"},
             QByteArray{"Sun Nov  6 08:49:37 1994"}}) {
            header = date;
            QCOMPARE(failure().retryAfterMs, std::optional<qint64>{0});
        }
    }

    void retryAfterHttpDatesIgnoreLocalDstGap()
    {
        constexpr auto ChildFlag = "BANDCAMP_DST_TEST_CHILD";
        if(qEnvironmentVariableIsEmpty(ChildFlag)) {
            QProcess child;
            auto environment = QProcessEnvironment::systemEnvironment();
            environment.insert(u"TZ"_s, u"America/New_York"_s);
            environment.insert(QString::fromLatin1(ChildFlag), u"1"_s);
            child.setProcessEnvironment(environment);
            child.start(QCoreApplication::applicationFilePath(),
                        {u"--client-tests"_s, u"retryAfterHttpDatesIgnoreLocalDstGap"_s});
            QVERIFY(child.waitForStarted(3000));
            QTRY_COMPARE_WITH_TIMEOUT(child.state(), QProcess::NotRunning, 10000);
            const QByteArray output = child.readAllStandardOutput() + child.readAllStandardError();
            QVERIFY2(child.exitStatus() == QProcess::NormalExit && child.exitCode() == 0, output.constData());
            return;
        }

        const QTimeZone zone{"America/New_York"};
        QVERIFY(zone.isValid());
        QCOMPARE(QTimeZone::systemTimeZoneId(), zone.id());
        QDateTime cursor   = QDateTime::currentDateTimeUtc();
        int previousOffset = zone.offsetFromUtc(cursor);
        QTimeZone::OffsetData transition;
        QDateTime target;
        for(int i = 0; i < 4; ++i) {
            transition = zone.nextTransition(cursor);
            QVERIFY(transition.atUtc.isValid());
            target = QDateTime{transition.atUtc.date(), QTime{2, 30}, Qt::UTC};
            if(transition.offsetFromUtc > previousOffset && target > QDateTime::currentDateTimeUtc()) {
                break;
            }
            previousOffset = transition.offsetFromUtc;
            cursor         = transition.atUtc.addSecs(1);
        }
        QVERIFY(transition.offsetFromUtc > previousOffset);
        QVERIFY(target > QDateTime::currentDateTimeUtc());
        QVERIFY((!QDateTime{target.date(), target.time(), zone}.isValid()));

        QByteArray header;
        FakeNetworkManager network;
        network.setResponder(
            [&header](const QNetworkRequest&) { return FakeResponse{.status = 429, .retryAfter = header}; });
        BandcampClient client{&network};
        for(const QString& format :
            {u"ddd, dd MMM yyyy HH:mm:ss 'GMT'"_s, u"dddd, dd-MMM-yy HH:mm:ss 'GMT'"_s, u"ddd MMM d HH:mm:ss yyyy"_s}) {
            header              = QLocale::c().toString(target, format).toLatin1();
            const auto response = fetchAndWait(client, AlbumUrl);
            QVERIFY(response.response.has_value());
            const auto& failure = std::get<BandcampFetchFailure>(*response.response);
            QVERIFY(failure.retryAfterMs.has_value());
            QVERIFY(*failure.retryAfterMs > MaxAttemptCooldownMs);
        }
    }

    void stuckAbortIsEventuallyDestroyed()
    {
        LogCapture logs{u"fy.bandcamp.fetch.warning=true"_s};
        FakeNetworkManager network;
        network.setResponder(
            [](const QNetworkRequest&) { return FakeResponse{.holdDelivery = true, .holdAfterAbort = true}; });
        BandcampClient client{&network};
        int calls     = 0;
        const auto id = client.fetch(AlbumUrl, [&calls](BandcampFetchOutcome outcome) {
            if(std::holds_alternative<ResolutionCancelled>(outcome)) {
                ++calls;
            }
        });
        QElapsedTimer elapsed;
        elapsed.start();
        client.cancel(id);
        QCOMPARE(network.liveReplyCount(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(calls, 1, ClientAbortSettlementTimeoutMs + 2000);
        QVERIFY(elapsed.elapsed() >= ClientAbortSettlementTimeoutMs);
        QTRY_COMPARE(network.liveReplyCount(), 0);
        const auto records = capturedLogsSnapshot();
        const auto warning = std::find_if(records.cbegin(), records.cend(), [](const CapturedLog& log) {
            return log.type == QtWarningMsg && log.message.contains(u"abort_settlement_timeout"_s);
        });
        QVERIFY(warning != records.cend());
        QVERIFY(warning->message.contains(u"https://artist.bandcamp.com/album/record"_s));
        QVERIFY(!warning->message.contains(u"SECRET"_s));
    }

    void oversizedBodyIsRejected()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) {
            return FakeResponse{.status = 200, .body = QByteArray(MaxPageBytes + 1, 'x')};
        });
        BandcampClient client{&network};

        const Fetched fetched = fetchAndWait(client, AlbumUrl);
        QVERIFY(fetched.response.has_value());
        const auto* failure = std::get_if<BandcampFetchFailure>(&*fetched.response);
        QVERIFY(failure);
        QCOMPARE(failure->error.code, ResolutionErrorCode::PageTooLarge);
    }

    void completionOnlyReadsEnforceExactByteBoundary()
    {
        FakeNetworkManager exactNetwork;
        exactNetwork.setResponder([](const QNetworkRequest&) {
            return FakeResponse{.status = 200, .body = QByteArray(MaxPageBytes, 'x'), .finalOnly = true};
        });
        BandcampClient exactClient{&exactNetwork};
        const Fetched exact = fetchAndWait(exactClient, AlbumUrl);
        QVERIFY(exact.response.has_value());
        QVERIFY(std::holds_alternative<ResolutionSuccess<BandcampFetchResponse>>(*exact.response));
        QCOMPARE(std::get<ResolutionSuccess<BandcampFetchResponse>>(*exact.response).value.body.size(), MaxPageBytes);
        QVERIFY(exactNetwork.largestReadRequest() <= 64 * 1024);

        FakeNetworkManager overNetwork;
        overNetwork.setResponder([](const QNetworkRequest&) {
            return FakeResponse{.status = 200, .body = QByteArray(MaxPageBytes + 1, 'x'), .finalOnly = true};
        });
        BandcampClient overClient{&overNetwork};
        const Fetched over = fetchAndWait(overClient, AlbumUrl);
        QVERIFY(over.response.has_value());
        const auto* failure = std::get_if<BandcampFetchFailure>(&*over.response);
        QVERIFY(failure);
        QCOMPARE(failure->error.code, ResolutionErrorCode::PageTooLarge);
        QVERIFY(overNetwork.largestReadRequest() <= 64 * 1024);
    }

    void chunkedResponseIsDrainedIncrementally()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) {
            return FakeResponse{.status          = 200,
                                .chunks          = {QByteArray("first"), QByteArray("-"), QByteArray("last")},
                                .chunkIntervalMs = 2};
        });
        BandcampClient client{&network};
        const Fetched fetched = fetchAndWait(client, AlbumUrl);
        QVERIFY(fetched.response.has_value());
        QVERIFY(std::holds_alternative<ResolutionSuccess<BandcampFetchResponse>>(*fetched.response));
        QCOMPARE(std::get<ResolutionSuccess<BandcampFetchResponse>>(*fetched.response).value.body,
                 QByteArray("first-last"));
    }

    void redirectsUseEffectiveUrlAndRejectHttpsDowngrade()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest& request) {
            if(request.url().path() == u"/album/record"_s) {
                return FakeResponse{.status = 302, .redirectTarget = QUrl(u"/moved/record"_s)};
            }
            return FakeResponse{.status = 200, .body = "ok"};
        });
        BandcampClient client{&network};
        const Fetched fetched = fetchAndWait(client, AlbumUrl);
        QVERIFY(fetched.response.has_value());
        const auto* success = std::get_if<ResolutionSuccess<BandcampFetchResponse>>(&*fetched.response);
        QVERIFY(success);
        QCOMPARE(success->value.url, QUrl(u"https://artist.bandcamp.com/moved/record"_s));
        QCOMPARE(network.requested.size(), 2);

        FakeNetworkManager downgradeNetwork;
        downgradeNetwork.setResponder([](const QNetworkRequest&) {
            return FakeResponse{.status = 302, .redirectTarget = QUrl(u"http://artist.bandcamp.com/plain"_s)};
        });
        BandcampClient downgradeClient{&downgradeNetwork};
        const Fetched rejected = fetchAndWait(downgradeClient, AlbumUrl);
        QVERIFY(rejected.response.has_value());
        const auto* failure = std::get_if<BandcampFetchFailure>(&*rejected.response);
        QVERIFY(failure);
        QCOMPARE(failure->error.code, ResolutionErrorCode::UnsupportedRequest);
        QCOMPARE(downgradeNetwork.requested.size(), 1);
    }

    void browserUserAgentIsSentOnEveryRedirectHop()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest& request) {
            if(request.header(QNetworkRequest::UserAgentHeader).toString()
               != u"Mozilla/5.0 (X11; Linux x86_64; rv:153.0) Gecko/20100101 Firefox/153.0"_s) {
                return FakeResponse{.status = 403};
            }
            if(request.url().host() == u"artist.bandcamp.com"_s) {
                return FakeResponse{.status = 301, .redirectTarget = QUrl(u"https://shop.artist.com/album/record"_s)};
            }
            return FakeResponse{.status = 200, .body = "<html>ok</html>"};
        });
        BandcampClient client{&network};

        const Fetched fetched = fetchAndWait(client, AlbumUrl);
        QVERIFY(fetched.response.has_value());
        const auto* success = std::get_if<ResolutionSuccess<BandcampFetchResponse>>(&*fetched.response);
        QVERIFY(success);
        QCOMPARE(success->value.url, QUrl(u"https://shop.artist.com/album/record"_s));
        QCOMPARE(success->value.body, QByteArray("<html>ok</html>"));
        QCOMPARE(network.requested.size(), 2);
    }

    void cancelledRedirectDoesNotStartAnotherRequest()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) {
            return FakeResponse{
                .status = 302, .redirectTarget = QUrl(u"/redirected"_s), .holdDelivery = true, .holdAfterAbort = true};
        });
        BandcampClient client{&network};
        int calls      = 0;
        bool cancelled = false;
        const auto id  = client.fetch(AlbumUrl, [&calls, &cancelled](BandcampFetchOutcome outcome) {
            ++calls;
            cancelled = std::holds_alternative<ResolutionCancelled>(outcome);
        });
        QTRY_COMPARE(network.liveReplyCount(), 1);

        client.cancel(id);
        QCoreApplication::processEvents();
        QCOMPARE(calls, 0);
        network.finishAbortedReplies();
        QTRY_COMPARE_WITH_TIMEOUT(calls, 1, 5000);

        QVERIFY(cancelled);
        QCOMPARE(network.requested.size(), 1);
    }

    void oversizedRedirectDoesNotStartAnotherRequest()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) {
            return FakeResponse{.status         = 302,
                                .body           = QByteArray(MaxPageBytes + 1, 'x'),
                                .redirectTarget = QUrl(u"/redirected"_s),
                                .finalOnly      = true};
        });
        BandcampClient client{&network};

        const Fetched fetched = fetchAndWait(client, AlbumUrl);
        QVERIFY(fetched.response.has_value());
        const auto* failure = std::get_if<BandcampFetchFailure>(&*fetched.response);
        QVERIFY(failure);
        QCOMPARE(failure->error.code, ResolutionErrorCode::PageTooLarge);
        QCOMPARE(network.requested.size(), 1);
    }

    void startFailureCompletesAsynchronously()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) -> FakeResponse { throw std::runtime_error("start failed"); });
        BandcampClient client{&network};
        int calls   = 0;
        bool failed = false;
        client.fetch(AlbumUrl, [&calls, &failed](BandcampFetchOutcome outcome) {
            ++calls;
            failed = std::holds_alternative<BandcampFetchFailure>(outcome);
        });

        QCOMPARE(calls, 0);
        QTRY_COMPARE_WITH_TIMEOUT(calls, 1, 5000);
        QVERIFY(failed);
    }

    void unsupportedSchemeIsRefusedWithoutRequest()
    {
        FakeNetworkManager network;
        BandcampClient client{&network};

        const Fetched fetched = fetchAndWait(client, QUrl(u"ftp://artist.bandcamp.com/album"_s));
        QVERIFY(fetched.id != 0);
        QVERIFY(fetched.response.has_value());
        const auto* failure = std::get_if<BandcampFetchFailure>(&*fetched.response);
        QVERIFY(failure);
        QCOMPARE(failure->error.code, ResolutionErrorCode::UnsupportedRequest);
        QVERIFY(network.requested.isEmpty());
    }

    void cancellationSettlesOnlyAfterPhysicalReplyFinishes()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest& request) {
            return FakeResponse{.status = 200, .body = request.url().path().toUtf8()};
        });
        BandcampClient client{&network};

        int cancelledCalls        = 0;
        bool cancellationReported = false;
        const auto id = client.fetch(AlbumUrl, [&cancelledCalls, &cancellationReported](BandcampFetchOutcome outcome) {
            ++cancelledCalls;
            cancellationReported = std::holds_alternative<ResolutionCancelled>(outcome);
        });
        QVERIFY(id != 0);
        client.cancel(id);
        client.cancel(id); // Cancelling twice is a no-op.

        // The next fetch finishes after the cancelled reply, so its callback proves
        // the cancelled one was drained.
        const Fetched later = fetchAndWait(client, u"https://artist.bandcamp.com/track/later"_s);
        QVERIFY(later.response.has_value());
        QCOMPARE(cancelledCalls, 1);
        QVERIFY(cancellationReported);
    }

    void asynchronousAbortRetainsReplyUntilPhysicalSettlement()
    {
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) {
            return FakeResponse{.status = 200, .body = "never delivered", .holdAfterAbort = true};
        });
        BandcampClient client{&network};
        int calls      = 0;
        bool cancelled = false;
        const auto id  = client.fetch(AlbumUrl, [&calls, &cancelled](BandcampFetchOutcome outcome) {
            ++calls;
            cancelled = std::holds_alternative<ResolutionCancelled>(outcome);
        });
        QTRY_COMPARE(network.liveReplyCount(), 1);
        client.cancel(id);
        QCoreApplication::processEvents();
        QCOMPARE(calls, 0);
        QCOMPARE(network.liveReplyCount(), 1);
        network.finishAbortedReplies();
        QTRY_COMPARE(calls, 1);
        QVERIFY(cancelled);
        QTRY_COMPARE(network.liveReplyCount(), 0);
    }

    void replyReadBufferIsBounded()
    {
        FakeNetworkManager network;
        network.setResponder(
            [](const QNetworkRequest&) { return FakeResponse{.status = 200, .body = "held", .holdDelivery = true}; });
        BandcampClient client{&network};
        bool finished = false;
        client.fetch(AlbumUrl, [&finished](BandcampFetchOutcome) { finished = true; });
        QTRY_COMPARE(network.liveReplyCount(), 1);
        const auto replies = network.replies();
        QVERIFY(replies.first());
        QCOMPARE(replies.first()->readBufferSize(), qint64{64 * 1024});
        network.releaseHeldResponses();
        QTRY_VERIFY(finished);
    }

    void destroyedReplySettlesWithoutFinished()
    {
        FakeNetworkManager network;
        network.setResponder(
            [](const QNetworkRequest&) { return FakeResponse{.status = 200, .body = "pending", .delayMs = 1000}; });
        BandcampClient client{&network};
        int calls   = 0;
        bool failed = false;
        client.fetch(AlbumUrl, [&calls, &failed](BandcampFetchOutcome outcome) {
            ++calls;
            failed = std::holds_alternative<BandcampFetchFailure>(outcome);
        });
        QTRY_COMPARE(network.liveReplyCount(), 1);
        const auto replies = network.replies();
        QVERIFY(replies.first());
        delete replies.first();
        QTRY_COMPARE_WITH_TIMEOUT(calls, 1, 5000);
        QVERIFY(failed);
        QCOMPARE(network.liveReplyCount(), 0);
    }

    void destroyedManagerSettlesPendingReplyExactlyOnce()
    {
        auto* network = new FakeNetworkManager;
        network->setResponder(
            [](const QNetworkRequest&) { return FakeResponse{.status = 200, .body = "pending", .delayMs = 1000}; });
        BandcampClient client{network};
        int calls   = 0;
        bool failed = false;
        client.fetch(AlbumUrl, [&calls, &failed](BandcampFetchOutcome outcome) {
            ++calls;
            failed = std::holds_alternative<BandcampFetchFailure>(outcome);
        });
        QTRY_COMPARE(network->liveReplyCount(), 1);
        delete network;
        QTRY_COMPARE_WITH_TIMEOUT(calls, 1, 5000);
        QVERIFY(failed);
        QCoreApplication::processEvents();
        QCOMPARE(calls, 1);
    }

    void destroyingClientDropsPendingCallbacks()
    {
        FakeNetworkManager network;
        int calls = 0;
        {
            BandcampClient client{&network};
            client.fetch(AlbumUrl, [&calls](BandcampFetchOutcome) { ++calls; });
        }

        QEventLoop loop;
        QTimer::singleShot(50, &loop, &QEventLoop::quit);
        loop.exec();
        QCOMPARE(calls, 0);
    }

    void traceEventsShareCorrelationAndStayRedacted()
    {
        LogCapture capture(u"fy.trace.bandcamp.*.debug=true"_s);

        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) { return FakeResponse{.status = 200, .body = "ok"}; });
        BandcampClient client{&network};

        CorrelationContext context;
        context.albumId       = 7;
        context.resourceUrl   = AlbumUrl;
        const Fetched fetched = fetchAndWait(client, AlbumUrl, context);
        QVERIFY(fetched.response.has_value());
        QVERIFY(std::holds_alternative<ResolutionSuccess<BandcampFetchResponse>>(*fetched.response));
        QCOMPARE(fetched.id, BandcampClient::RequestId{1});

        const QStringList started   = traceLines(u"fetch_started"_s);
        const QStringList completed = traceLines(u"fetch_completed"_s);
        QCOMPARE(started.size(), 1);
        QCOMPARE(completed.size(), 1);
        QVERIFY(started.first().startsWith(u"album=7 fetch_started "_s));
        QVERIFY(started.first().contains(u"url=https://artist.bandcamp.com/album/record"_s));
        QVERIFY(completed.first().startsWith(u"album=7 fetch_completed "_s));
        QVERIFY(completed.first().contains(u"url=https://artist.bandcamp.com/album/record "_s));
        QVERIFY(completed.first().contains(u"outcome=ok"_s));
        QVERIFY(completed.first().contains(u"status=200"_s));
        QVERIFY(completed.first().contains(u"bytes=2"_s));
        QVERIFY(completed.first().contains(u"elapsedMs="_s));
        QVERIFY(!completed.first().contains(u"SECRET"_s));
        QVERIFY(!completed.first().contains(u"fragment"_s));
        QVERIFY(!completed.first().contains(u'\n'));

        for(const CapturedLog& log : capturedLogs()) {
            QVERIFY(!log.message.contains(u"SECRET"_s));
        }
    }

    void redirectedFetchTraceCompletesOnce()
    {
        LogCapture capture(u"fy.trace.bandcamp.fetch.debug=true"_s);
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest& request) {
            if(request.url().path() == u"/album/record"_s) {
                return FakeResponse{.status = 302, .redirectTarget = QUrl{u"/album/moved"_s}};
            }
            return FakeResponse{.status = 200, .body = "redirected"};
        });
        BandcampClient client{&network};

        const Fetched fetched = fetchAndWait(client, AlbumUrl, {.albumId = 11});
        QVERIFY(fetched.response.has_value());
        QVERIFY(std::holds_alternative<ResolutionSuccess<BandcampFetchResponse>>(*fetched.response));
        QCOMPARE(network.requested.size(), qsizetype{2});
        const QStringList started   = traceLines(u"fetch_started"_s);
        const QStringList completed = traceLines(u"fetch_completed"_s);
        QCOMPARE(started.size(), 1);
        QCOMPARE(completed.size(), 1);
        QVERIFY(completed.first().contains(u"url=https://artist.bandcamp.com/album/moved"_s));
        QVERIFY(completed.first().contains(u"outcome=ok"_s));
        QVERIFY(completed.first().contains(u"status=200"_s));
        QVERIFY(completed.first().contains(u"elapsedMs="_s));
        for(const CapturedLog& log : capturedLogs()) {
            QVERIFY(!log.message.contains(u"SECRET"_s));
            QVERIFY(!log.message.contains(u"fragment"_s));
        }
    }

    void rejectedRedirectTraceCompletesOnce()
    {
        LogCapture capture(u"fy.trace.bandcamp.fetch.debug=true"_s);
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) {
            return FakeResponse{.status = 302, .redirectTarget = QUrl{u"http://artist.bandcamp.com/plain"_s}};
        });
        BandcampClient client{&network};

        const Fetched fetched = fetchAndWait(client, AlbumUrl);
        QVERIFY(fetched.response.has_value());
        QVERIFY(std::holds_alternative<BandcampFetchFailure>(*fetched.response));
        const QStringList started   = traceLines(u"fetch_started"_s);
        const QStringList completed = traceLines(u"fetch_completed"_s);
        QCOMPARE(started.size(), 1);
        QCOMPARE(completed.size(), 1);
        QVERIFY(completed.first().contains(u"outcome=failed"_s));
        QVERIFY(completed.first().contains(u"status=302"_s));
        QVERIFY(completed.first().contains(u"elapsedMs="_s));
    }

    void byteLimitTraceCompletesOnce()
    {
        LogCapture capture(u"fy.trace.bandcamp.fetch.debug=true"_s);
        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) {
            return FakeResponse{.status = 200, .body = QByteArray(MaxPageBytes + 1, 'x')};
        });
        BandcampClient client{&network};

        const Fetched fetched = fetchAndWait(client, AlbumUrl);
        QVERIFY(fetched.response.has_value());
        const auto* failure = std::get_if<BandcampFetchFailure>(&*fetched.response);
        QVERIFY(failure);
        QCOMPARE(failure->error.code, ResolutionErrorCode::PageTooLarge);
        const QStringList started   = traceLines(u"fetch_started"_s);
        const QStringList completed = traceLines(u"fetch_completed"_s);
        QCOMPARE(started.size(), 1);
        QCOMPARE(completed.size(), 1);
        QVERIFY(completed.first().contains(u"outcome=failed"_s));
        QVERIFY(completed.first().contains(u"status=200"_s));
        QVERIFY(completed.first().contains(u"bytes=20971521"_s));
        QVERIFY(completed.first().contains(u"elapsedMs="_s));
    }

    void resourceOnlyFetchLogsUrlOnce()
    {
        LogCapture capture(u"fy.trace.bandcamp.*.debug=true"_s);

        FakeNetworkManager network;
        network.setResponder([](const QNetworkRequest&) { return FakeResponse{.status = 200, .body = "ok"}; });
        BandcampClient client{&network};

        CorrelationContext context;
        context.resourceUrl   = AlbumUrl;
        const Fetched fetched = fetchAndWait(client, AlbumUrl, context);
        QVERIFY(fetched.response.has_value());

        const QStringList started   = traceLines(u"fetch_started"_s);
        const QStringList completed = traceLines(u"fetch_completed"_s);
        QCOMPARE(started.size(), 1);
        QCOMPARE(completed.size(), 1);
        QVERIFY(started.first().startsWith(u"url=https://artist.bandcamp.com/album/record fetch_started"_s));
        QCOMPARE(started.first().count(u"url="_s), 1);
        QVERIFY(completed.first().startsWith(u"url=https://artist.bandcamp.com/album/record fetch_completed "_s));
        QCOMPARE(completed.first().count(u"url="_s), 1);
    }

    void cancellationIsSilent()
    {
        LogCapture capture(u"fy.trace.bandcamp.*.debug=true"_s);

        FakeNetworkManager network;
        network.setResponder(
            [](const QNetworkRequest&) { return FakeResponse{.holdDelivery = true, .holdAfterAbort = true}; });
        BandcampClient client{&network};
        bool cancelled = false;

        CorrelationContext context;
        context.albumId = 9;
        const auto id   = client.fetch(
            AlbumUrl,
            [&cancelled](BandcampFetchOutcome outcome) {
                cancelled = std::holds_alternative<ResolutionCancelled>(outcome);
            },
            context);
        QTRY_COMPARE(network.liveReplyCount(), qsizetype{1});
        QCOMPARE(traceLines(u"fetch_started"_s).size(), 1);
        client.cancel(id);
        QCoreApplication::processEvents();
        QCOMPARE(traceLines(u"fetch_completed"_s).size(), 0);
        network.finishAbortedReplies();
        QTRY_VERIFY(cancelled);

        const QStringList completed = traceLines(u"fetch_completed"_s);
        QCOMPARE(completed.size(), 1);
        QVERIFY(completed.first().contains(u"outcome=cancelled"_s));
        QVERIFY(completed.first().contains(u"elapsedMs="_s));
        for(const CapturedLog& log : capturedLogs()) {
            QVERIFY(log.type != QtWarningMsg);
            QVERIFY(log.type != QtCriticalMsg);
            QVERIFY(log.type != QtFatalMsg);
            QVERIFY(!log.message.contains(u"SECRET"_s));
        }
    }
};

int runClientTests(int argc, char** argv)
{
    ClientTests tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "bandcampclienttests.moc"
