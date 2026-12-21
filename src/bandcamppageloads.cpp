#include "bandcamppageloads_p.h"

#include "bandcampdiagnostics.h"
#include "bandcamplogging.h"
#include "bandcamporchestrator.h"
#include "bandcampworkerdelivery_p.h"

#include <QElapsedTimer>
#include <QHash>
#include <QMetaObject>
#include <QNetworkAccessManager>
#include <QPointer>
#include <QRunnable>
#include <QThreadPool>
#include <QTimer>

#include <utility>

namespace Fooyin::Bandcamp {
namespace {
class PageLoad : public QObject
{
public:
    using Finished = std::function<void(PageLoad*, ReleaseParseOutcome)>;

    PageLoad(QNetworkAccessManager* network, QUrl url, BandcampAttemptPolicy policy,
             std::shared_ptr<BandcampWorkflowSlots> capacity, BandcampPageParser parser, Finished finished,
             QObject* parent)
        : QObject{parent}
        , m_client{new BandcampClient(network, this)}
        , m_url{std::move(url)}
        , m_policy{policy}
        , m_attempts{policy, this}
        , m_slots{std::move(capacity)}
        , m_parser{std::move(parser)}
        , m_finished{std::move(finished)}
    {
        m_context.resourceUrl = m_url;
        connect(&m_attempts, &BandcampAttemptSupervisor::attemptTimedOut, this, [this]() { timedOut(); });
        connect(&m_attempts, &BandcampAttemptSupervisor::retryReady, this, [this]() {
            m_retryReady = true;
            tryStart();
        });
        connect(m_slots.get(), &BandcampWorkflowSlots::capacityAvailable, this, [this]() {
            if(!m_reported && m_waiting && m_retryReady && !m_slotHeld) {
                QTimer::singleShot(0, this, [this]() { tryStart(); });
            }
        });
    }

    ~PageLoad() override
    {
        m_delivery->stop();
        m_stop->store(true, std::memory_order_relaxed);
        m_attempts.stop();
    }

    void start()
    {
        m_elapsed.start();
        m_attempts.resetBudget();
        m_waiting = true;
        tryStart();
    }

    void cancel()
    {
        if(m_reported) {
            return;
        }
        m_reported = true;
        m_waiting  = false;
        m_stop->store(true, std::memory_order_relaxed);
        m_attempts.stop();
        if(m_attempts.attemptActive()) {
            m_attempts.abandon();
            m_client->cancel(m_requestId);
        }
        settle();
    }

    const QUrl& url() const
    {
        return m_url;
    }

    BandcampAttemptPolicy policy() const
    {
        return m_policy;
    }

private:
    void tryStart()
    {
        if(m_reported || !m_waiting || !m_retryReady || m_slotHeld || !m_slots->tryAcquire()) {
            return;
        }
        m_slotHeld            = true;
        m_waiting             = false;
        m_lastStatus          = 0;
        const quint64 attempt = m_attempts.issueAttempt();
        const QPointer<PageLoad> guard{this};
        m_requestId = m_client->fetch(
            m_url,
            [guard, attempt](BandcampFetchOutcome outcome) {
                if(guard) {
                    guard->onFetch(attempt, std::move(outcome));
                }
            },
            m_context);
    }

    void releaseSlot()
    {
        if(m_slotHeld) {
            m_slotHeld = false;
            m_slots->release();
        }
    }

    void retry(const ResolutionError& error, int status, int delay)
    {
        m_waiting    = true;
        m_retryReady = false;
        m_attempts.beginRetry(delay);
        logResolutionRetry(m_context, error, status, m_attempts);
    }

    void timedOut()
    {
        if(m_reported) {
            return;
        }
        const bool fetching         = m_attempts.attemptActive();
        const ResolutionError error = makeResolutionError(
            ResolutionErrorCode::Timeout, fetching ? ResolutionStage::Fetch : ResolutionStage::Parse,
            m_context.resourceUrl, 0, QStringLiteral("resource"), QStringLiteral("page attempt timed out"));
        if(fetching) {
            m_attempts.abandon();
            const auto requestId = std::exchange(m_requestId, 0);
            if(m_attempts.canRetry()) {
                retry(error, 0, m_attempts.cooldownMs());
                m_client->cancel(requestId);
                return;
            }
            m_client->cancel(requestId);
        }
        m_stop->store(true, std::memory_order_relaxed);
        finish(ResolutionFailure{error});
    }

    void onFetch(quint64 attempt, BandcampFetchOutcome outcome)
    {
        const bool current = m_attempts.deliver(attempt);
        if(!current || m_reported) {
            releaseSlot();
            if(!m_reported) {
                tryStart();
            }
            settle();
            return;
        }
        m_requestId = 0;
        if(const auto* failure = std::get_if<BandcampFetchFailure>(&outcome)) {
            m_lastStatus     = failure->httpStatus;
            const auto delay = m_attempts.retryDelay(*failure);
            if(m_attempts.canRetry() && isRetriableFetchFailure(*failure) && delay) {
                retry(failure->error, failure->httpStatus, *delay);
                releaseSlot();
                return;
            }
            const ResolutionFailure result{failure->error};
            releaseSlot();
            finish(result);
            return;
        }
        if(std::holds_alternative<ResolutionCancelled>(outcome)) {
            releaseSlot();
            finish(ResolutionCancelled{});
            return;
        }
        auto response         = std::get<ResolutionSuccess<BandcampFetchResponse>>(std::move(outcome)).value;
        m_context.resourceUrl = response.url;
        parse(std::move(response.body), response.url);
    }

    void parse(QByteArray body, const QUrl& effectiveUrl)
    {
        m_workerActive = true;
        const QPointer<PageLoad> guard{this};
        const auto parser   = m_parser;
        const auto stop     = m_stop;
        const auto delivery = m_delivery;
        const auto context  = m_context;
        QThreadPool::globalInstance()->start(
            QRunnable::create([guard, parser, stop, delivery, context, effectiveUrl, body = std::move(body)]() mutable {
                ReleaseParseOutcome outcome = ResolutionCancelled{};
                if(!stop->load(std::memory_order_relaxed)) {
                    outcome = parser(body, effectiveUrl, context, stop.get());
                }
                delivery->post([guard, outcome = std::move(outcome)]() mutable {
                    if(!guard) {
                        return;
                    }
                    guard->m_workerActive = false;
                    guard->releaseSlot();
                    if(!guard) {
                        return;
                    }
                    if(!guard->m_reported) {
                        guard->finish(std::move(outcome));
                    }
                    else {
                        guard->settle();
                    }
                });
            }));
    }

    void finish(ReleaseParseOutcome outcome)
    {
        if(m_reported) {
            return;
        }
        m_reported = true;
        m_waiting  = false;
        m_attempts.stop();
        if(const auto* failure = std::get_if<ResolutionFailure>(&outcome)) {
            auto error    = failure->error;
            error.trackId = 0;
            logResolutionFailure(m_context, error, m_lastStatus, m_attempts, m_elapsed.elapsed());
        }
        const QPointer<PageLoad> guard{this};
        const auto finished = m_finished;
        finished(this, std::move(outcome));
        if(guard) {
            settle();
        }
    }

    void settle()
    {
        if(m_reported && !m_slotHeld && !m_workerActive && m_attempts.idle()) {
            deleteLater();
        }
    }

    BandcampClient* m_client;
    QUrl m_url;
    BandcampAttemptPolicy m_policy;
    BandcampAttemptSupervisor m_attempts;
    std::shared_ptr<BandcampWorkflowSlots> m_slots;
    BandcampPageParser m_parser;
    Finished m_finished;
    std::shared_ptr<std::atomic_bool> m_stop{std::make_shared<std::atomic_bool>(false)};
    std::shared_ptr<BandcampWorkerDelivery> m_delivery{std::make_shared<BandcampWorkerDelivery>(this)};
    CorrelationContext m_context;
    BandcampClient::RequestId m_requestId{0};
    QElapsedTimer m_elapsed;
    int m_lastStatus{0};
    bool m_waiting{false};
    bool m_retryReady{true};
    bool m_slotHeld{false};
    bool m_workerActive{false};
    bool m_reported{false};
};
} // namespace

struct BandcampPageLoads::Impl
{
    struct Subscriber
    {
        QPointer<QObject> receiver;
        Callback callback;
        PageLoad* load{nullptr};
        QMetaObject::Connection destroyed;
    };

    BandcampPageLoads* owner;
    QPointer<QNetworkAccessManager> network;
    std::shared_ptr<BandcampWorkflowSlots> capacity;
    BandcampPageParser parser;
    BandcampPolicyProvider policy;
    QHash<QString, PageLoad*> loads;
    QHash<Subscription, Subscriber> subscribers;
    Subscription nextId{1};

    Impl(BandcampPageLoads* parent, QNetworkAccessManager* manager, std::shared_ptr<BandcampWorkflowSlots> pool,
         BandcampPageParser pageParser, BandcampPolicyProvider provider)
        : owner{parent}
        , network{manager}
        , capacity{std::move(pool)}
        , parser{std::move(pageParser)}
        , policy{std::move(provider)}
    { }

    void removeLive(PageLoad* load)
    {
        const QString key = load->url().toString(QUrl::FullyEncoded);
        if(loads.value(key) == load) {
            loads.remove(key);
        }
    }

    void deliver(PageLoad* load, ReleaseParseOutcome outcome)
    {
        removeLive(load);
        const BandcampAttemptPolicy loadPolicy = load->policy();
        QList<Subscription> ids;
        for(auto it = subscribers.cbegin(); it != subscribers.cend(); ++it) {
            if(it->load == load) {
                ids.append(it.key());
            }
        }
        const QPointer<BandcampPageLoads> guard{owner};
        for(Subscription id : std::as_const(ids)) {
            auto it = subscribers.find(id);
            if(it == subscribers.end() || it->load != load) {
                continue;
            }
            Subscriber subscriber = std::move(it.value());
            subscribers.erase(it);
            QObject::disconnect(subscriber.destroyed);
            if(subscriber.receiver) {
                subscriber.callback(outcome, loadPolicy);
                if(!guard) {
                    return;
                }
            }
        }
    }

    void withdraw(Subscription id)
    {
        auto it = subscribers.find(id);
        if(it == subscribers.end()) {
            return;
        }
        PageLoad* load = it->load;
        QObject::disconnect(it->destroyed);
        subscribers.erase(it);
        for(auto current = subscribers.cbegin(); current != subscribers.cend(); ++current) {
            if(current->load == load) {
                return;
            }
        }
        removeLive(load);
        load->cancel();
    }
};

BandcampPageLoads::BandcampPageLoads(QNetworkAccessManager* network, std::shared_ptr<BandcampWorkflowSlots> capacity,
                                     BandcampPageParser parser, BandcampPolicyProvider policy, QObject* parent)
    : QObject{parent}
    , m_impl{std::make_unique<Impl>(this, network, std::move(capacity), std::move(parser), std::move(policy))}
{ }

BandcampPageLoads::~BandcampPageLoads() = default;

BandcampPageLoads::Subscription BandcampPageLoads::subscribe(const QUrl& url, QObject* receiver, Callback callback)
{
    const QString key = url.toString(QUrl::FullyEncoded);
    PageLoad* load    = m_impl->loads.value(key);
    if(!load) {
        load = new PageLoad{
            m_impl->network,
            url,
            m_impl->policy(),
            m_impl->capacity,
            m_impl->parser,
            [this](PageLoad* page, ReleaseParseOutcome outcome) { m_impl->deliver(page, std::move(outcome)); },
            this};
        m_impl->loads.insert(key, load);
        QTimer::singleShot(0, load, [load]() { load->start(); });
    }
    else {
        qCDebug(BANDCAMP_TRACE_RESOLVE).noquote()
            << formatTraceEvent(CorrelationContext{.resourceUrl = url}, QStringLiteral("page_load_joined"), {});
    }
    while(m_impl->nextId == 0 || m_impl->subscribers.contains(m_impl->nextId)) {
        ++m_impl->nextId;
    }
    const Subscription id = m_impl->nextId++;
    const auto connection = connect(receiver, &QObject::destroyed, this, [this, id]() { withdraw(id); });
    m_impl->subscribers.insert(id, Impl::Subscriber{receiver, std::move(callback), load, connection});
    return id;
}

void BandcampPageLoads::withdraw(Subscription subscription)
{
    m_impl->withdraw(subscription);
}

BandcampAttemptPolicy BandcampPageLoads::policy() const
{
    return m_impl->policy();
}
} // namespace Fooyin::Bandcamp
