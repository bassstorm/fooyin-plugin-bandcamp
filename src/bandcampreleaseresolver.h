#pragma once

#include "bandcamporchestrator.h"

#include <QObject>
#include <QVector>

#include <memory>

namespace Fooyin::Bandcamp {
class BandcampPageLoads;
class BandcampWorkflowSlots;

// Operation-local resolution policy. One operation owns one value and never shares or mutates it.
struct BandcampResolutionPolicy
{
    BandcampAlbumAdmissionMode albumAdmission{BandcampAlbumAdmissionMode::Strict};
    // Metadata refinement is orthogonal to admission: a scope is admitted by `albumAdmission` either way.
    bool refineMetadata{true};
};

class BandcampReleaseResolver : public QObject
{
    Q_OBJECT

public:
    // The caller supplies album or track requests with non-empty, unique keys.
    BandcampReleaseResolver(BandcampPageLoads* pageLoads, QVector<BandcampReleaseRequest> requests,
                            OperationOptions options, BandcampResolutionPolicy policy,
                            std::shared_ptr<BandcampWorkflowSlots> workflowSlots, QObject* parent = nullptr);
    ~BandcampReleaseResolver() override;

    void start();
    void cancel();
    [[nodiscard]] bool isComplete() const;
    [[nodiscard]] qsizetype completedOutcomeCount() const;

signals:
    void keyedOutcomeReady(const QString& key, const Fooyin::Bandcamp::BandcampResolutionOutcome& outcome);
    void activeCountChanged(qsizetype active);
    void completed();
    void physicallyQuiescent();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
} // namespace Fooyin::Bandcamp
