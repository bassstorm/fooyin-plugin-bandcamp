#include "bandcampattemptsupervisor.h"

#include <algorithm>

namespace Fooyin::Bandcamp {
BandcampAttemptSupervisor::BandcampAttemptSupervisor(BandcampAttemptPolicy policy, QObject* parent)
    : QObject{parent}
    , m_policy{policy}
{
    m_deadline.setSingleShot(true);
    QObject::connect(&m_deadline, &QTimer::timeout, this, &BandcampAttemptSupervisor::attemptTimedOut);
    m_cooldown.setSingleShot(true);
    m_cooldown.setTimerType(Qt::PreciseTimer);
    QObject::connect(&m_cooldown, &QTimer::timeout, this, [this]() {
        m_retryPending = false;
        emit retryReady();
    });
}

void BandcampAttemptSupervisor::resetBudget()
{
    m_retriesLeft = m_policy.maxAttempts - 1;
}

quint64 BandcampAttemptSupervisor::issueAttempt()
{
    m_active = true;
    m_deadline.start(m_policy.attemptTimeoutMs);
    ++m_outstanding;
    return ++m_attempt;
}

bool BandcampAttemptSupervisor::deliver(quint64 id)
{
    --m_outstanding;
    if(id != m_attempt) {
        return false;
    }
    m_active = false;
    return true;
}

void BandcampAttemptSupervisor::abandon()
{
    m_active = false;
    ++m_attempt;
}

bool BandcampAttemptSupervisor::attemptActive() const
{
    return m_active;
}

bool BandcampAttemptSupervisor::canRetry() const
{
    return m_retriesLeft > 0;
}

int BandcampAttemptSupervisor::retriesLeft() const
{
    return m_retriesLeft;
}

int BandcampAttemptSupervisor::attemptsMade() const
{
    return m_policy.maxAttempts - m_retriesLeft;
}

int BandcampAttemptSupervisor::maxAttempts() const
{
    return m_policy.maxAttempts;
}

int BandcampAttemptSupervisor::cooldownMs() const
{
    return m_retryPending ? m_retryDelayMs : m_policy.cooldownMs;
}

std::optional<int> BandcampAttemptSupervisor::retryDelay(const BandcampFetchFailure& failure) const
{
    qint64 delay = m_policy.cooldownMs;
    if((failure.httpStatus == 429 || failure.httpStatus == 503) && failure.retryAfterMs) {
        delay = std::max(delay, *failure.retryAfterMs);
    }
    if(delay > MaxAttemptCooldownMs) {
        return std::nullopt;
    }
    return static_cast<int>(delay);
}

void BandcampAttemptSupervisor::beginRetry(int delayMs)
{
    --m_retriesLeft;
    m_deadline.stop();
    m_retryPending = true;
    m_retryDelayMs = delayMs < 0 ? m_policy.cooldownMs : delayMs;
    m_cooldown.start(m_retryDelayMs);
}

void BandcampAttemptSupervisor::stop()
{
    m_deadline.stop();
    m_cooldown.stop();
    m_retryPending = false;
}

bool BandcampAttemptSupervisor::idle() const
{
    return !m_active && !m_retryPending && m_outstanding == 0;
}
} // namespace Fooyin::Bandcamp
