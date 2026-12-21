#pragma once

#include "bandcampattemptsupervisor.h"
#include "bandcampparser.h"

#include <QObject>

#include <atomic>
#include <functional>
#include <memory>

class QNetworkAccessManager;

namespace Fooyin::Bandcamp {
class BandcampWorkflowSlots;

using BandcampPolicyProvider = std::function<BandcampAttemptPolicy()>;

class BandcampPageLoads : public QObject
{
public:
    using Subscription = quint64;
    using Callback     = std::function<void(const ReleaseParseOutcome&, const BandcampAttemptPolicy&)>;

    BandcampPageLoads(QNetworkAccessManager* network, std::shared_ptr<BandcampWorkflowSlots> capacity,
                      BandcampPageParser parser, BandcampPolicyProvider policy, QObject* parent = nullptr);
    ~BandcampPageLoads() override;

    Subscription subscribe(const QUrl& url, QObject* receiver, Callback callback);
    void withdraw(Subscription subscription);
    [[nodiscard]] BandcampAttemptPolicy policy() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
} // namespace Fooyin::Bandcamp
