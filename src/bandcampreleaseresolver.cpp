#include "bandcampreleaseresolver.h"

#include "bandcampassembly.h"
#include "bandcampdiagnostics.h"
#include "bandcamplogging.h"
#include "bandcamppageloads_p.h"
#include "bandcamppostprocessor.h"
#include "bandcampworkerdelivery_p.h"

#include <QElapsedTimer>
#include <QMetaObject>
#include <QPointer>
#include <QRunnable>
#include <QThreadPool>
#include <QTimer>

#include <atomic>
#include <functional>
#include <optional>
#include <type_traits>
#include <utility>

namespace Fooyin::Bandcamp {
namespace {
ResolutionError parentFailure(const ResolutionError& cause, const QUrl& parentUrl, qint64 trackId)
{
    const ResolutionStage stage
        = cause.stage == ResolutionStage::Parse ? ResolutionStage::Parse : ResolutionStage::Acquire;
    return makeResolutionError(ResolutionErrorCode::ParentUnavailable, stage, parentUrl, trackId,
                               cause.field.isEmpty() ? QStringLiteral("parent") : cause.field,
                               QStringLiteral("required album parent failed: %1").arg(cause.reason));
}

void logAdmittedTrack(const BandcampTrack& track, const QString& albumArtist, bool standalone,
                      const CorrelationContext& context)
{
    if(!BANDCAMP_TRACKS().isDebugEnabled()) {
        return;
    }
    QList<DiagnosticField> fields;
    if(track.trackNumber > 0) {
        fields.append(DiagnosticField::number(QStringLiteral("num"), track.trackNumber));
    }
    fields.append(DiagnosticField::text(QStringLiteral("title"), track.title));
    if(standalone || track.artist != albumArtist) {
        fields.append(DiagnosticField::text(QStringLiteral("artist"), track.artist));
    }
    fields.append(DiagnosticField::number(QStringLiteral("durationMs"), track.durationMs));
    qCDebug(BANDCAMP_TRACKS).noquote() << formatTraceEvent(context, QStringLiteral("admitted"), fields);
}

// One record closes every non-cancelled release scope, so `release_resolve_completed` reads as the scope's verdict
// and `grep release_resolve_` covers every outcome. Cancellation stays silent.
void logReleaseResolveCompleted(const CorrelationContext& scope, const BandcampResolutionOutcome& outcome,
                                qint64 elapsedMs)
{
    if(std::holds_alternative<ResolutionCancelled>(outcome)) {
        return;
    }
    const bool failed = std::holds_alternative<ResolutionFailure>(outcome);
    QList<DiagnosticField> fields{
        DiagnosticField::text(QStringLiteral("outcome"), failed ? QStringLiteral("failed") : QStringLiteral("ok"))};
    // The scope's own correlation, never the error's: an album scope stays album-correlated even when one child
    // stopped it, and the child is named by the cause record beside this one.
    CorrelationContext context = scope;
    QUrl sourceUrl             = scope.resourceUrl;
    if(const auto* failure = std::get_if<ResolutionFailure>(&outcome)) {
        fields.append(DiagnosticField::text(QStringLiteral("code"), resolutionErrorCodeName(failure->error.code)));
    }
    else {
        std::visit(
            [&fields, &context, &sourceUrl](const auto& data) {
                using Data = std::decay_t<decltype(data)>;
                if constexpr(std::is_same_v<Data, BandcampAlbum>) {
                    const auto& album = data.metadata;
                    context           = context.withAlbum(album.id);
                    sourceUrl         = QUrl(album.sourceUrl);
                    // `trackTotal` is the declared member count, so the gap is what relaxed admission dropped.
                    const qsizetype declared = album.trackTotal;
                    const qsizetype admitted = data.tracks.size();
                    fields.append(DiagnosticField::text(QStringLiteral("title"), album.title));
                    fields.append(DiagnosticField::text(QStringLiteral("artist"), album.artist));
                    fields.append(DiagnosticField::number(QStringLiteral("tracks"), admitted));
                    fields.append(DiagnosticField::number(QStringLiteral("declaredTracks"), declared));
                    fields.append(DiagnosticField::number(QStringLiteral("discardedTracks"), declared - admitted));
                    fields.append(
                        DiagnosticField::text(QStringLiteral("releaseDate"), album.releaseDate.toString(Qt::ISODate)));
                }
                else {
                    context = context.withTrack(data.track.id);
                    if(data.album) {
                        context = context.withAlbum(data.album->id);
                    }
                    sourceUrl = QUrl(data.track.sourceUrl);
                    fields.append(DiagnosticField::text(QStringLiteral("title"), data.track.title));
                    fields.append(DiagnosticField::text(QStringLiteral("artist"), data.track.artist));
                    fields.append(DiagnosticField::text(QStringLiteral("releaseDate"),
                                                        data.track.releaseDate.toString(Qt::ISODate)));
                }
            },
            std::get<ResolutionSuccess<BandcampResolvedData>>(outcome).value);
    }
    // Before an entity ID is known the record prefix already leads with the URL, so the field would repeat it.
    if(context.albumId > 0 || context.trackId > 0) {
        fields.append(DiagnosticField::url(QStringLiteral("url"), sourceUrl));
    }
    fields.append(DiagnosticField::number(QStringLiteral("elapsedMs"), elapsedMs));
    qCInfo(BANDCAMP_RESOLVE).noquote() << formatTraceEvent(context, QStringLiteral("release_resolve_completed"),
                                                           fields);
}

BandcampResolutionOutcome resolveScope(const BandcampPageUrl& page, const ReleaseCandidate& primary,
                                       const ReleaseCandidate* parent, const BandcampResolutionPolicy& policy,
                                       CorrelationContext context, const std::atomic_bool* stop)
{
    if(stop->load(std::memory_order_relaxed)) {
        return ResolutionCancelled{};
    }
    if(page.kind == BandcampPageKind::Album) {
        const auto* candidate = std::get_if<AlbumCandidate>(&primary);
        if(!candidate) {
            return ResolutionFailure{makeResolutionError(ResolutionErrorCode::MalformedPage, ResolutionStage::Parse,
                                                         context.resourceUrl, 0, QStringLiteral("identity"),
                                                         QStringLiteral("parsed resource is not an album"))};
        }
        auto admission = admitAlbum(*candidate, context, policy.albumAdmission, stop);
        if(const auto* failure = std::get_if<ResolutionFailure>(&admission)) {
            return *failure;
        }
        if(std::holds_alternative<ResolutionCancelled>(admission)) {
            return ResolutionCancelled{};
        }
        AlbumAdmission refined = std::get<ResolutionSuccess<AlbumAdmission>>(std::move(admission)).value;
        if(policy.refineMetadata) {
            postProcessAlbum(refined, stop);
        }
        if(stop->load(std::memory_order_relaxed)) {
            return ResolutionCancelled{};
        }
        const auto albumContext = context.withAlbum(refined.album.metadata.id);
        for(const BandcampTrack& track : std::as_const(refined.album.tracks)) {
            logAdmittedTrack(track, refined.album.metadata.artist, false, albumContext.withTrack(track.id));
        }
        return ResolutionSuccess<BandcampResolvedData>{BandcampResolvedData{std::move(refined.album)}};
    }

    const auto* track = std::get_if<TrackPageCandidate>(&primary);
    if(!track) {
        return ResolutionFailure{makeResolutionError(ResolutionErrorCode::MalformedPage, ResolutionStage::Parse,
                                                     context.resourceUrl, 0, QStringLiteral("identity"),
                                                     QStringLiteral("parsed resource is not a track"))};
    }
    if(track->track.id.isUsable()) {
        context.trackId = track->track.id.value;
    }
    ResolutionOutcome<TrackAdmission> admission = ResolutionCancelled{};
    if(!parent) {
        admission = admitStandaloneTrack(*track, context, stop);
    }
    else {
        const auto* album = std::get_if<AlbumCandidate>(parent);
        if(!album) {
            return ResolutionFailure{makeResolutionError(
                ResolutionErrorCode::ParentUnavailable, ResolutionStage::Parse, context.resourceUrl, context.trackId,
                QStringLiteral("parent.resource"), QStringLiteral("parent response did not identify an album"))};
        }
        admission = admitAlbumTrack(*track, *album, context, stop);
    }
    if(const auto* failure = std::get_if<ResolutionFailure>(&admission)) {
        return *failure;
    }
    if(std::holds_alternative<ResolutionCancelled>(admission)) {
        return ResolutionCancelled{};
    }
    TrackAdmission refined = std::get<ResolutionSuccess<TrackAdmission>>(std::move(admission)).value;
    if(policy.refineMetadata) {
        postProcessTrack(refined, stop);
    }
    if(stop->load(std::memory_order_relaxed)) {
        return ResolutionCancelled{};
    }
    CorrelationContext resolvedContext = context;
    if(refined.result.album) {
        resolvedContext = resolvedContext.withAlbum(refined.result.album->id);
        logAdmittedTrack(refined.result.track, refined.result.album->artist, false, resolvedContext);
    }
    else {
        logAdmittedTrack(refined.result.track, {}, true, resolvedContext);
    }
    return ResolutionSuccess<BandcampResolvedData>{BandcampResolvedData{std::move(refined.result)}};
}

CorrelationContext releaseRequestContext(const BandcampReleaseRequest& request)
{
    const CorrelationContext context = CorrelationContext{}.withResourceUrl(QUrl(request.page.url));
    if(request.id <= 0) {
        return context;
    }
    return request.page.kind == BandcampPageKind::Track ? context.withTrack(request.id) : context.withAlbum(request.id);
}

class BandcampReleaseWorkflow : public QObject
{
public:
    using OutcomeCallback = std::function<void(const QString&, BandcampResolutionOutcome)>;
    using SettledCallback = std::function<void(const QString&)>;

    BandcampReleaseWorkflow(BandcampPageLoads* loads, BandcampReleaseRequest request,
                            std::shared_ptr<BandcampWorkflowSlots> capacity, BandcampResolutionPolicy policy,
                            OutcomeCallback outcomeCallback, SettledCallback settledCallback, QObject* parent)
        : QObject{parent}
        , m_loads{loads}
        , m_request{std::move(request)}
        , m_slots{std::move(capacity)}
        , m_policy{policy}
        , m_outcomeCallback{std::move(outcomeCallback)}
        , m_settledCallback{std::move(settledCallback)}
        , m_context{releaseRequestContext(m_request)}
    {
        m_deadline.setSingleShot(true);
        connect(&m_deadline, &QTimer::timeout, this, [this]() {
            m_stop->store(true, std::memory_order_relaxed);
            report(ResolutionFailure{makeResolutionError(
                       ResolutionErrorCode::Timeout, ResolutionStage::Refine, m_context.resourceUrl, m_context.trackId,
                       QStringLiteral("resource"), QStringLiteral("scope resolution timed out"))},
                   true);
        });
        connect(m_slots.get(), &BandcampWorkflowSlots::capacityAvailable, this, [this]() {
            if(!m_reported && m_waiting) {
                QTimer::singleShot(0, this, [this]() { tryResolve(); });
            }
        });
    }

    ~BandcampReleaseWorkflow() override
    {
        m_delivery->stop();
        m_stop->store(true, std::memory_order_relaxed);
        if(m_subscription && m_loads) {
            m_loads->withdraw(m_subscription);
        }
    }

    void start()
    {
        m_elapsed.start();
        load(QUrl{m_request.page.url}, false);
    }

    void cancel()
    {
        if(m_reported) {
            return;
        }
        m_stop->store(true, std::memory_order_relaxed);
        if(m_subscription && m_loads) {
            m_loads->withdraw(std::exchange(m_subscription, 0));
        }
        report(ResolutionCancelled{}, false);
    }

private:
    void load(const QUrl& url, bool parent)
    {
        m_context.resourceUrl = url;
        const QPointer<BandcampReleaseWorkflow> guard{this};
        m_subscription = m_loads->subscribe(
            url, this, [guard, parent, url](const ReleaseParseOutcome& outcome, const BandcampAttemptPolicy& policy) {
                if(guard) {
                    guard->m_subscription = 0;
                    guard->onPage(parent, url, outcome, policy);
                }
            });
    }

    void onPage(bool parent, const QUrl& url, const ReleaseParseOutcome& outcome, const BandcampAttemptPolicy& policy)
    {
        if(m_reported) {
            return;
        }
        if(const auto* failure = std::get_if<ResolutionFailure>(&outcome)) {
            const QUrl failedUrl = failure->error.resourceUrl.isValid() ? failure->error.resourceUrl : url;
            report(parent ? BandcampResolutionOutcome{ResolutionFailure{
                                parentFailure(failure->error, failedUrl, m_context.trackId)}}
                          : BandcampResolutionOutcome{*failure},
                   false);
            return;
        }
        if(std::holds_alternative<ResolutionCancelled>(outcome)) {
            report(ResolutionCancelled{}, false);
            return;
        }
        m_timeoutMs                       = policy.attemptTimeoutMs;
        const ReleaseCandidate& candidate = std::get<ResolutionSuccess<ReleaseCandidate>>(outcome).value;
        if(parent) {
            const auto* album = std::get_if<AlbumCandidate>(&candidate);
            if(!album) {
                report(ResolutionFailure{makeResolutionError(
                           ResolutionErrorCode::ParentUnavailable, ResolutionStage::Parse, url, m_context.trackId,
                           QStringLiteral("parent.resource"),
                           QStringLiteral("parent response did not identify an album"))},
                       true);
                return;
            }
            if(album->id.isUsable()) {
                m_context = m_context.withAlbum(album->id.value);
            }
            m_parent = candidate;
            requestResolve();
            return;
        }
        if(m_request.page.kind == BandcampPageKind::Album) {
            if(const auto* album = std::get_if<AlbumCandidate>(&candidate); album && album->id.isUsable()) {
                m_context = m_context.withAlbum(album->id.value);
            }
            m_primary = candidate;
            requestResolve();
            return;
        }
        const auto* track = std::get_if<TrackPageCandidate>(&candidate);
        if(!track) {
            report(ResolutionFailure{makeResolutionError(ResolutionErrorCode::MalformedPage, ResolutionStage::Parse,
                                                         url, 0, QStringLiteral("identity"),
                                                         QStringLiteral("parsed resource is not a track"))},
                   true);
            return;
        }
        if(track->track.id.isUsable()) {
            m_context.trackId = track->track.id.value;
        }
        const ParentRequirement requirement = classifyParentEvidence(*track, m_context);
        if(const auto* failure = std::get_if<ResolutionFailure>(&requirement)) {
            report(*failure, true);
            return;
        }
        m_primary = candidate;
        if(std::holds_alternative<StandaloneParentEvidence>(requirement)) {
            requestResolve();
            return;
        }
        const auto& required = std::get<RequiredAlbumParent>(requirement);
        if(required.albumId) {
            m_context = m_context.withAlbum(*required.albumId);
        }
        load(required.url, true);
    }

    void requestResolve()
    {
        m_waiting = true;
        tryResolve();
    }

    void tryResolve()
    {
        if(m_reported || !m_waiting || !m_slots->tryAcquire()) {
            return;
        }
        m_waiting      = false;
        m_workerActive = true;
        m_deadline.start(m_timeoutMs);
        auto primary = std::move(*m_primary);
        m_primary.reset();
        auto parent     = std::move(m_parent);
        const auto page = m_request.page;
        auto context    = m_context;
        if(page.kind == BandcampPageKind::Album) {
            context.resourceUrl = QUrl(page.url);
            context.trackId     = 0;
        }
        const auto stop     = m_stop;
        const auto delivery = m_delivery;
        const auto policy   = m_policy;
        const QPointer<BandcampReleaseWorkflow> guard{this};
        QThreadPool::globalInstance()->start(
            QRunnable::create([guard, page, policy, primary = std::move(primary), parent = std::move(parent), context,
                               stop, delivery]() mutable {
                BandcampResolutionOutcome outcome
                    = resolveScope(page, primary, parent ? &*parent : nullptr, policy, context, stop.get());
                delivery->post([guard, outcome = std::move(outcome)]() mutable {
                    if(!guard) {
                        return;
                    }
                    guard->m_workerActive = false;
                    guard->m_slots->release();
                    if(!guard) {
                        return;
                    }
                    if(!guard->m_reported) {
                        guard->report(std::move(outcome), true);
                    }
                    else {
                        guard->settle();
                    }
                });
            }));
    }

    void report(BandcampResolutionOutcome outcome, bool logFailure)
    {
        if(m_reported) {
            return;
        }
        m_reported = true;
        m_deadline.stop();
        if(const auto* failure = std::get_if<ResolutionFailure>(&outcome); failure && logFailure) {
            logResolutionFailure(m_context, failure->error, 0);
        }
        logReleaseResolveCompleted(m_context, outcome, m_elapsed.elapsed());
        const QPointer<BandcampReleaseWorkflow> guard{this};
        const auto callback = m_outcomeCallback;
        const QString key   = m_request.key;
        callback(key, std::move(outcome));
        if(guard) {
            settle();
        }
    }

    void settle()
    {
        if(!m_reported || m_workerActive || m_settled) {
            return;
        }
        m_settled           = true;
        const auto callback = m_settledCallback;
        const QString key   = m_request.key;
        callback(key);
    }

    QPointer<BandcampPageLoads> m_loads;
    BandcampReleaseRequest m_request;
    std::shared_ptr<BandcampWorkflowSlots> m_slots;
    BandcampResolutionPolicy m_policy;
    OutcomeCallback m_outcomeCallback;
    SettledCallback m_settledCallback;
    int m_timeoutMs{DefaultAttemptTimeoutMs};
    CorrelationContext m_context;
    std::shared_ptr<std::atomic_bool> m_stop{std::make_shared<std::atomic_bool>(false)};
    std::shared_ptr<BandcampWorkerDelivery> m_delivery{std::make_shared<BandcampWorkerDelivery>(this)};
    std::optional<ReleaseCandidate> m_primary;
    std::optional<ReleaseCandidate> m_parent;
    BandcampPageLoads::Subscription m_subscription{0};
    QTimer m_deadline;
    QElapsedTimer m_elapsed;
    bool m_waiting{false};
    bool m_workerActive{false};
    bool m_reported{false};
    bool m_settled{false};
};
} // namespace

struct BandcampReleaseResolver::Impl
{
    BandcampReleaseResolver* owner;
    BandcampPageLoads* loads;
    QVector<BandcampReleaseRequest> pending;
    OperationOptions options;
    BandcampResolutionPolicy policy;
    std::shared_ptr<BandcampWorkflowSlots> capacity;
    QHash<QString, BandcampReleaseWorkflow*> active;
    QHash<QString, BandcampResolutionOutcome> outcomes;
    qsizetype nextRequest{0};
    qsizetype deliveryDepth{0};
    bool started{false};
    bool cancelled{false};
    bool completionSent{false};
    bool quietSent{false};
    bool pumpQueued{false};

    Impl(BandcampReleaseResolver* resolver, BandcampPageLoads* pageLoads, QVector<BandcampReleaseRequest> requests,
         OperationOptions operationOptions, BandcampResolutionPolicy resolutionPolicy,
         std::shared_ptr<BandcampWorkflowSlots> pool)
        : owner{resolver}
        , loads{pageLoads}
        , pending{std::move(requests)}
        , options{operationOptions}
        , policy{resolutionPolicy}
        , capacity{std::move(pool)}
    { }

    void start()
    {
        if(started) {
            return;
        }
        started = true;
        pump();
    }

    void cancel()
    {
        if(cancelled || completionSent) {
            return;
        }
        cancelled = true;
        const QPointer<BandcampReleaseResolver> guard{owner};
        while(nextRequest < pending.size()) {
            publish(pending.at(nextRequest++).key, ResolutionCancelled{});
            if(!guard) {
                return;
            }
        }
        const auto running = active.values();
        for(BandcampReleaseWorkflow* workflow : running) {
            workflow->cancel();
            if(!guard) {
                return;
            }
        }
        maybeComplete();
    }

    void pump()
    {
        if(!started || cancelled) {
            maybeComplete();
            return;
        }
        while(nextRequest < pending.size() && active.size() < options.parallelism) {
            const auto request = pending.at(nextRequest++);
            auto* workflow     = new BandcampReleaseWorkflow{
                loads,
                request,
                capacity,
                policy,
                [this](const QString& key, BandcampResolutionOutcome outcome) { publish(key, std::move(outcome)); },
                [this](const QString& key) { workflowSettled(key); },
                owner};
            active.insert(request.key, workflow);
            const QPointer<BandcampReleaseResolver> guard{owner};
            emit owner->activeCountChanged(active.size());
            if(!guard) {
                return;
            }
            if(cancelled || completionSent) {
                return;
            }
            workflow->start();
            if(!guard || cancelled || completionSent) {
                return;
            }
        }
        maybeComplete();
    }

    void publish(const QString& key, BandcampResolutionOutcome outcome)
    {
        if(outcomes.contains(key)) {
            return;
        }
        outcomes.insert(key, std::move(outcome));
        const BandcampResolutionOutcome result = outcomes.constFind(key).value();
        const QPointer<BandcampReleaseResolver> guard{owner};
        ++deliveryDepth;
        emit owner->keyedOutcomeReady(key, result);
        if(!guard) {
            return;
        }
        --deliveryDepth;
        maybeComplete();
    }

    void workflowSettled(const QString& key)
    {
        auto it = active.find(key);
        if(it == active.end()) {
            return;
        }
        auto* workflow = it.value();
        active.erase(it);
        workflow->deleteLater();
        const QPointer<BandcampReleaseResolver> guard{owner};
        emit owner->activeCountChanged(active.size());
        if(!guard) {
            return;
        }
        maybeComplete();
        if(guard) {
            schedulePump();
        }
    }

    void schedulePump()
    {
        if(pumpQueued || !started || cancelled) {
            return;
        }
        pumpQueued = true;
        QTimer::singleShot(0, owner, [this]() {
            pumpQueued = false;
            pump();
        });
    }

    void maybeComplete()
    {
        if(deliveryDepth) {
            return;
        }
        if(started && !completionSent && outcomes.size() == pending.size()) {
            completionSent = true;
            const QPointer<BandcampReleaseResolver> guard{owner};
            emit owner->completed();
            if(!guard) {
                return;
            }
        }
        if(completionSent && active.isEmpty() && !quietSent) {
            quietSent = true;
            emit owner->physicallyQuiescent();
        }
    }
};

BandcampReleaseResolver::BandcampReleaseResolver(BandcampPageLoads* pageLoads, QVector<BandcampReleaseRequest> requests,
                                                 OperationOptions options, BandcampResolutionPolicy policy,
                                                 std::shared_ptr<BandcampWorkflowSlots> workflowSlots, QObject* parent)
    : QObject{parent}
    , m_impl{std::make_unique<Impl>(this, pageLoads, std::move(requests), options, policy, std::move(workflowSlots))}
{ }

BandcampReleaseResolver::~BandcampReleaseResolver() = default;
void BandcampReleaseResolver::start()
{
    m_impl->start();
}
void BandcampReleaseResolver::cancel()
{
    m_impl->cancel();
}
bool BandcampReleaseResolver::isComplete() const
{
    return m_impl->completionSent;
}
qsizetype BandcampReleaseResolver::completedOutcomeCount() const
{
    return m_impl->outcomes.size();
}
} // namespace Fooyin::Bandcamp
