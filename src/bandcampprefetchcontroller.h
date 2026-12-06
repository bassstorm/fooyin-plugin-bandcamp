#pragma once

#include "bandcampfooyintrack.h"
#include "bandcamplibrarygateway.h"
#include "bandcampresolutionservice.h"
#include "bandcampsettings.h"

#include <core/player/playerdefs.h>

#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QTimer>

#include <functional>
#include <memory>
#include <optional>

namespace Fooyin {
class PlayerController;
}

namespace Fooyin::Bandcamp {
class BandcampPrefetchController final : public QObject
{
    Q_OBJECT

public:
    using SettingsLoader   = std::function<BandcampSettings()>;
    using OperationRunning = std::function<bool()>;

    BandcampPrefetchController(BandcampResolutionService* service, BandcampLibraryGateway* gateway,
                               std::shared_ptr<BandcampTransportHandoff> transportHandoff,
                               Fooyin::PlayerController* player, SettingsLoader settingsLoader,
                               OperationRunning operationRunning, QObject* parent = nullptr, int debounceMs = 850,
                               int cooldownMs = 300'000);
    ~BandcampPrefetchController() override;

    void shutdown();

private slots:
    void handleUpcomingChanged(const Fooyin::Player::UpcomingTrack& upcoming);
    void handlePlayStateChanged(Fooyin::Player::PlayState state, Fooyin::Player::PlayState previous);
    void handleAutoTransitionsChanged(bool enabled);

private:
    struct AnnouncedCandidate
    {
        quint64 itemId{0};
        qint64 trackId{0};
        std::optional<BandcampPersistedTransport> transport;
    };

    void fireDebounce();
    void acceptScope(const BandcampScopeResult& result);
    void cancelActiveWork();
    void scheduleCandidate();
    [[nodiscard]] bool gatesAllowStart(const BandcampSettings& settings) const;
    [[nodiscard]] bool candidateNeedsRefresh(const AnnouncedCandidate& candidate, qint64 nowMs,
                                             qint64 refreshWindowMs) const;
    [[nodiscard]] bool isCooledDown(const AnnouncedCandidate& candidate, qint64 nowMs);
    void addCooldown(const AnnouncedCandidate& candidate, qint64 nowMs);
    void pruneCooldowns(qint64 nowMs);
    void failPrefetch(const AnnouncedCandidate& candidate, const QString& reason, bool alreadyLogged = false);
    [[nodiscard]] static QString occurrenceKey(const AnnouncedCandidate& candidate);

    static constexpr qsizetype MaxCooldownEntries = 64;

    QPointer<BandcampResolutionService> m_service;
    QPointer<BandcampLibraryGateway> m_gateway;
    std::shared_ptr<BandcampTransportHandoff> m_transportHandoff;
    QPointer<Fooyin::PlayerController> m_player;
    SettingsLoader m_settingsLoader;
    OperationRunning m_operationRunning;
    QTimer m_debounce;
    QElapsedTimer m_elapsed;
    std::optional<AnnouncedCandidate> m_candidate;
    QHash<QString, qint64> m_cooldowns;
    qint64 m_operationRefreshWindowMs{0};
    BandcampOperationId m_operationId{0};
    qint64 m_cooldownMs{300'000};
    Fooyin::Player::PlayState m_playState{Fooyin::Player::PlayState::Stopped};
    bool m_autoTransitionsEnabled{false};
    bool m_shutdown{false};
};
} // namespace Fooyin::Bandcamp
