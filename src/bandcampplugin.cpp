#include "bandcampplugin.h"

#include "bandcampdiagnostics.h"
#include "bandcampfooyintrack.h"
#include "bandcampimportcontroller.h"
#include "bandcamplogging.h"
#include "bandcampprefetchcontroller.h"
#include "bandcampprogressdialog.h"
#include "bandcamprefreshcontroller.h"
#include "bandcampsettings.h"
#include "bandcampsettingsdialog.h"
#include "bandcampstreamprobe.h"
#include "bandcampurldialog.h"

#include <core/coresettings.h>
#include <core/network/networkaccessmanager.h>
#include <core/network/remoteioservice.h>
#include <core/playlist/playlist.h>
#include <core/playlist/playlisthandler.h>

#include <core/plugins/coreplugincontext.h>
#include <gui/guiconstants.h>
#include <gui/playlist/currentplaylistcontroller.h>
#include <gui/playlist/playlistinteractor.h>
#include <gui/plugins/guiplugincontext.h>
#include <gui/trackselectioncontroller.h>
#include <utils/actions/actioncontainer.h>
#include <utils/actions/actionmanager.h>
#include <utils/actions/command.h>
#include <utils/utils.h>

#include <QAction>
#include <QDateTime>
#include <QDesktopServices>
#include <QMainWindow>
#include <QMenu>
#include <QMessageBox>
#include <QUrl>

#include <functional>
#include <utility>

using namespace Qt::StringLiterals;

namespace Fooyin::Bandcamp {
namespace {
class BandcampSettingsProvider : public PluginSettingsProvider
{
protected:
    QDialog* createSettings(QWidget* parent) override
    {
        return new BandcampSettingsDialog(parent);
    }
};

void openReleasePages(const QList<QUrl>& urls)
{
    int failed{0};
    for(const QUrl& url : urls) {
        if(!QDesktopServices::openUrl(url)) {
            ++failed;
            qCWarning(BANDCAMP_UI).noquote()
                << formatTraceEvent(CorrelationContext{.resourceUrl = url}, QStringLiteral("open_release_failed"), {});
        }
    }
    qCInfo(BANDCAMP_UI).noquote() << formatTraceEvent(
        CorrelationContext{}, QStringLiteral("open_release_pages_completed"),
        {DiagnosticField::number(QStringLiteral("requested"), urls.size()),
         DiagnosticField::number(QStringLiteral("failed"), failed)});
}

} // namespace

void BandcampPlugin::initialise(const CorePluginContext& context)
{
    m_network = context.networkAccess;
    BandcampResolutionServiceDependencies resolutionDependencies;
    resolutionDependencies.attemptPolicy
        = [settings = std::make_shared<FySettings>(), reader = std::make_shared<BandcampAttemptPolicyReader>()]() {
              return reader->read(*settings);
          };
    m_service          = new BandcampResolutionService(m_network.get(), this, std::move(resolutionDependencies));
    m_remoteIo         = new Fooyin::RemoteIoService(context.networkAccess, context.settingsManager, this);
    m_streamProbe      = new BandcampStreamProbe(context.audioLoader, m_remoteIo, this);
    m_libraryGateway   = new BandcampLibraryGateway{fooyinLibraryApi(context.library, context.playlistHandler), this};
    m_transportHandoff = std::make_shared<BandcampTransportHandoff>();
    m_playbackBridge   = std::make_shared<BandcampPlaybackBridge>(
        m_service, context.audioLoader, m_remoteIo, context.settingsManager,
        fooyinLibraryApi(context.library, context.playlistHandler), m_libraryGateway, this, m_transportHandoff);
    m_prefetchController = new BandcampPrefetchController{m_service,
                                                          m_libraryGateway,
                                                          m_transportHandoff,
                                                          context.playerController,
                                                          []() {
                                                              FySettings settings;
                                                              return loadBandcampSettings(settings);
                                                          },
                                                          [this]() { return operationRunning(); },
                                                          this};
}

BandcampPlugin::~BandcampPlugin()
{
    shutdown();
}

void BandcampPlugin::shutdown()
{
    const auto dialogs = std::exchange(m_dialogs, {});
    for(const QPointer<QDialog>& dialog : dialogs) {
        delete dialog.data();
    }

    const auto imports = std::exchange(m_imports, {});
    for(const QPointer<BandcampImportController>& controller : imports) {
        if(controller) {
            controller->cancel();
            delete controller.data();
        }
    }

    const auto refreshes = std::exchange(m_refreshes, {});
    for(const QPointer<BandcampRefreshController>& operation : refreshes) {
        if(operation) {
            operation->cancel();
            delete operation.data();
        }
    }

    if(m_prefetchController) {
        m_prefetchController->shutdown();
        delete std::exchange(m_prefetchController, nullptr);
    }

    if(m_playbackBridge) {
        m_playbackBridge->shutdown();
    }

    if(m_transportHandoff) {
        m_transportHandoff->clear();
    }

    if(m_streamProbe) {
        m_streamProbe->shutdown();
        delete std::exchange(m_streamProbe, nullptr);
    }

    if(m_libraryGateway) {
        m_libraryGateway->cancel();
        delete std::exchange(m_libraryGateway, nullptr);
    }

    delete m_remoteIo.data();
    delete std::exchange(m_service, nullptr);
}

void BandcampPlugin::trackDialog(QDialog* dialog)
{
    m_dialogs.append(dialog);
    QObject::connect(dialog, &QObject::destroyed, this, [this, dialog]() { m_dialogs.removeAll(dialog); });
}

bool BandcampPlugin::operationRunning() const
{
    for(const QPointer<BandcampImportController>& controller : m_imports) {
        if(controller && !controller->isFinished()) {
            return true;
        }
    }
    for(const QPointer<BandcampRefreshController>& operation : m_refreshes) {
        if(operation && !operation->isFinished()) {
            return true;
        }
    }
    return false;
}

void BandcampPlugin::showOperationRunningMessage()
{
    QMessageBox::information(Utils::getMainWindow(), tr("Bandcamp"),
                             tr("A Bandcamp import or stream refresh is already running. Wait for it to finish "
                                "or cancel it first."));
}

QString BandcampPlugin::inputName() const
{
    return tr("Bandcamp");
}

InputCreator BandcampPlugin::inputCreator() const
{
    return bandcampInputCreator(m_playbackBridge);
}

std::unique_ptr<PluginSettingsProvider> BandcampPlugin::settingsProvider() const
{
    return std::make_unique<BandcampSettingsProvider>();
}

void BandcampPlugin::initialise(const GuiPluginContext& context)
{
    m_playlistSelection  = context.playlistSelection;
    m_playlistInteractor = context.playlistInteractor;

    auto* addUrlAction = new QAction(tr("Add &Bandcamp URL…"), this);
    addUrlAction->setStatusTip(tr("Add Bandcamp albums, tracks, or discographies by URL"));
    auto* command = context.actionManager->registerAction(addUrlAction, "File.AddBandcampUrl");
    command->setCategories({tr("File")});
    context.actionManager->actionContainer(Constants::Menus::File)->addAction(command, Actions::Groups::One);

    QObject::connect(addUrlAction, &QAction::triggered, this, &BandcampPlugin::showAddUrlDialog);
    if(context.trackSelection) {
        TrackSelectionController* trackSelection = context.trackSelection;
        const auto registerBandcampAction
            = [trackSelection, this](const char* actionId, const QString& title,
                                     std::function<void(const Fooyin::TrackList&)> clickHandler) {
                  return trackSelection->registerTrackContextAction(
                      this, TrackContextMenuArea::Track, "Bandcamp.Menu", actionId, title,
                      [this, title, clickHandler](QMenu* menu, const Fooyin::TrackSelection& selection) {
                          auto* action = menu->addAction(title);
                          if(!containsBandcampTrack(selection.tracks)) {
                              action->setEnabled(false);
                              return;
                          }
                          connect(action, &QAction::triggered, this,
                                  [tracks = selection.tracks, clickHandler]() { clickHandler(tracks); });
                      });
              };
        const bool registered
            = trackSelection->registerTrackContextSubmenu(
                  this, TrackContextMenuArea::Track, Constants::Menus::Context::TrackSelection, "Bandcamp.Menu",
                  tr("Bandcamp"), Constants::Menus::Context::TrackFinalSeparator)
           && registerBandcampAction("Bandcamp.RefreshStreams", tr("Refresh"),
                                     [this](const Fooyin::TrackList& tracks) { refreshSelectedTracks(tracks); })
           && registerBandcampAction("Bandcamp.OpenInBrowser", tr("Open in browser"),
                                     [](const Fooyin::TrackList& tracks) {
                                         const QList<QUrl> urls = bandcampReleaseUrls(tracks);
                                         if(!urls.isEmpty()) {
                                             openReleasePages(urls);
                                         }
                                     });
        if(!registered) {
            qCWarning(BANDCAMP_UI) << "Failed to register the Bandcamp track context menu";
        }
    }
    else {
        qCWarning(BANDCAMP_UI)
            << "Track selection controller unavailable; Bandcamp track context menu was not registered";
    }
}

void BandcampPlugin::refreshSelectedTracks(const Fooyin::TrackList& tracks)
{
    if(!m_service) {
        return;
    }
    if(operationRunning()) {
        showOperationRunningMessage();
        return;
    }
    FySettings fySettings;
    const auto settings = loadBandcampSettings(fySettings);
    const QPointer<Fooyin::PlaylistInteractor> interactor{m_playlistInteractor};
    auto* operation = new BandcampRefreshController{
        m_service,
        tracks,
        makeOperationOptions(settings),
        fooyinLibraryApi(interactor ? interactor->library() : nullptr, interactor ? interactor->handler() : nullptr),
        this,
        m_libraryGateway};
    m_refreshes.append(operation);
    QObject::connect(operation, &QObject::destroyed, this, [this, operation]() { m_refreshes.removeAll(operation); });
    auto* dialog = new BandcampProgressDialog(BandcampDialogMode::Refresh, Utils::getMainWindow());
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    trackDialog(dialog);
    connect(operation, &BandcampRefreshController::progressChanged, dialog,
            &BandcampProgressDialog::updateRefreshProgress);
    connect(operation, &BandcampRefreshController::finished, dialog, &BandcampProgressDialog::finishRefresh);
    connect(operation, &BandcampRefreshController::finished, operation, &QObject::deleteLater);
    connect(dialog, &QDialog::finished, operation, &BandcampRefreshController::cancel);
    dialog->show();
    operation->start(QDateTime::currentMSecsSinceEpoch());
}

void BandcampPlugin::showAddUrlDialog()
{
    if(operationRunning()) {
        showOperationRunningMessage();
        return;
    }
    auto* dialog = new BandcampUrlDialog(Utils::getMainWindow());
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    trackDialog(dialog);
    QObject::connect(dialog, &BandcampUrlDialog::urlsSubmitted, this, &BandcampPlugin::onUrlsSubmitted);
    dialog->open();
}

void BandcampPlugin::onUrlsSubmitted(const QList<BandcampPageUrl>& urls, bool forceNewPlaylist,
                                     BandcampAlbumAdmissionMode albumMode)
{
    qCInfo(BANDCAMP_UI).noquote() << formatTraceEvent(
        CorrelationContext{}, QStringLiteral("import_started"),
        {DiagnosticField::number(QStringLiteral("urls"), urls.size()),
         DiagnosticField::text(QStringLiteral("albumAdmission"), albumAdmissionModeName(albumMode))});
    if(!m_service) {
        qCWarning(BANDCAMP_UI) << "Bandcamp service is not available; URLs were not resolved";
        return;
    }

    FySettings fySettings;
    const BandcampSettings settings = loadBandcampSettings(fySettings);
    qCDebug(BANDCAMP_SETTINGS).noquote() << formatTraceEvent(
        CorrelationContext{}, QStringLiteral("settings"),
        {DiagnosticField::number(QStringLiteral("parallelism"), settings.parallelism),
         DiagnosticField::number(QStringLiteral("timeoutMs"), settings.attemptTimeoutMs),
         DiagnosticField::number(QStringLiteral("maxAttempts"), settings.maxAttempts),
         DiagnosticField::number(QStringLiteral("cooldownMs"), settings.attemptCooldownMs),
         DiagnosticField::text(QStringLiteral("discographyOrder"), discographyOrderName(settings.discographyOrder)),
         DiagnosticField::number(QStringLiteral("refreshWindowMin"), settings.prePlaybackRefreshWindowMinutes)});

    const Fooyin::UId selectedPlaylistId
        = m_playlistSelection ? m_playlistSelection->currentPlaylistId() : Fooyin::UId{};
    const auto submission = m_service->submitImport(urls, makeOperationOptions(settings), albumMode);
    if(const auto* rejected = std::get_if<BandcampSubmissionRejected>(&submission)) {
        qCWarning(BANDCAMP_UI).noquote() << "Bandcamp request was rejected:" << rejected->error.reason;
        auto* dialog = new BandcampProgressDialog(BandcampDialogMode::Import, Utils::getMainWindow());
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        trackDialog(dialog);
        dialog->showRejection(rejected->error);
        dialog->show();
        return;
    }

    const BandcampOperationId id = std::get<BandcampOperationAccepted>(submission).id;
    QPointer<Fooyin::PlaylistInteractor> interactor{m_playlistInteractor};
    QPointer<Fooyin::PlaylistHandler> handler{interactor ? interactor->handler() : nullptr};

    BandcampPlaylistApi playlistApi;
    playlistApi.owner           = interactor;
    playlistApi.ownersAvailable = [interactor, handler]() {
        return interactor && handler;
    };
    playlistApi.inspect = [interactor, handler](const Fooyin::UId& playlistId) {
        if(!interactor || !handler) {
            return BandcampPlaylistAvailability::OwnerUnavailable;
        }
        Fooyin::Playlist* playlist = handler->playlistById(playlistId);
        if(!playlist) {
            return BandcampPlaylistAvailability::Missing;
        }
        if(playlist->isTemporary()) {
            return BandcampPlaylistAvailability::Temporary;
        }
        if(playlist->isAutoPlaylist()) {
            return BandcampPlaylistAvailability::Automatic;
        }
        if(playlist->isLocked()) {
            return BandcampPlaylistAvailability::Locked;
        }
        return BandcampPlaylistAvailability::Writable;
    };
    playlistApi.createNew = [handler](const QString& name) -> std::optional<Fooyin::UId> {
        if(!handler) {
            return std::nullopt;
        }
        Fooyin::Playlist* playlist = handler->createNewPlaylist(name);
        if(!playlist) {
            return std::nullopt;
        }
        return playlist->id();
    };
    // The interactor's tracksToPlaylist() also activates the target playlist on every batch, which steals focus
    // during long imports. Appending through the handler writes in the background only.
    playlistApi.insert = [handler](const Fooyin::UId& playlistId, const Fooyin::TrackList& tracks) {
        if(handler && !tracks.empty()) {
            handler->appendToPlaylist(playlistId, tracks);
        }
    };

    auto* dialog = new BandcampProgressDialog(BandcampDialogMode::Import, Utils::getMainWindow());
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    trackDialog(dialog);
    auto* controller = new BandcampImportController{
        id,
        urls,
        forceNewPlaylist,
        selectedPlaylistId,
        fooyinLibraryApi(interactor ? interactor->library() : nullptr, handler),
        std::move(playlistApi),
        [service = QPointer<BandcampResolutionService>{m_service}](BandcampOperationId operationId) {
            if(service) {
                service->cancel(operationId);
            }
        },
        m_streamProbe,
        settings.probeStreamsOnImport,
        this,
        m_libraryGateway};
    m_imports.append(controller);
    QObject::connect(controller, &QObject::destroyed, this, [this, controller]() { m_imports.removeAll(controller); });

    QObject::connect(m_service, &BandcampResolutionService::scopeResolved, controller,
                     [controller](const BandcampScopeResult& result) { controller->acceptScopeResult(result); });
    QObject::connect(m_service, &BandcampResolutionService::progressChanged, controller,
                     [controller](const BandcampOperationProgress& progress) { controller->acceptProgress(progress); });
    QObject::connect(m_service, &BandcampResolutionService::operationFinished, controller,
                     [controller](const BandcampOperationSummary& summary) { controller->finishResolution(summary); });
    QObject::connect(controller, &BandcampImportController::progressChanged, dialog,
                     &BandcampProgressDialog::updateProgress);
    QObject::connect(controller, &BandcampImportController::integrationError, dialog,
                     &BandcampProgressDialog::showIntegrationError);
    QObject::connect(controller, &BandcampImportController::finished, dialog, &BandcampProgressDialog::finish);
    QObject::connect(controller, &BandcampImportController::finished, controller,
                     [controller]() { controller->deleteLater(); });
    QObject::connect(controller, &BandcampImportController::finished, this,
                     [selection = m_playlistSelection](const BandcampImportSummary& summary) {
                         if(selection && summary.createdPlaylistId.isValid() && summary.added > 0) {
                             selection->changeCurrentPlaylist(summary.createdPlaylistId);
                         }
                     });
    QObject::connect(dialog, &QDialog::finished, controller, &BandcampImportController::cancel);
    dialog->show();
    controller->start();
}
} // namespace Fooyin::Bandcamp
