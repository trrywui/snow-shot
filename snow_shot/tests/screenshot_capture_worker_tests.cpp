#include "screenshotcaptureworker.h"
#include "snow_shot/diagnostics/diagnostics.h"
#include "snow_shot/presentation/capture/screenshotcapturepolicy.h"
#include "snow_shot/presentation/screenshotcapturecoordinator.h"
#include "snow_shot/storage/applicationstorage.h"
#include "snow_shot/storage/settingsadapters.h"

#include "snow_capture.h"

#ifdef Q_OS_MACOS
#include <CoreGraphics/CGDirectDisplay.h>
#endif

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QEventLoop>
#include <QFile>
#include <QJsonDocument>
#include <QSemaphore>
#include <QTemporaryDir>
#include <QTimer>
#include <QThread>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <optional>

struct SnowCaptureDesktopLayoutImpl {
    uint32_t displayId = 1;
    size_t displayCount = 1;
};

struct SnowCaptureDesktopSessionImpl {
    SnowCaptureDesktopSessionConfig config{};
    bool prepared = false;
    QVector<std::uint32_t> excludedWindowIds;
    uint32_t cachedDisplayId = 1;
    size_t cachedDisplayCount = 1;
};

struct SnowCaptureFrameLeaseImpl {
    std::shared_ptr<std::array<uint8_t, 4>> pixels =
        std::make_shared<std::array<uint8_t, 4>>(std::array<uint8_t, 4>{10, 20, 30, 255});
};

struct SnowCaptureScreenshotResultImpl {
    uint8_t backend = SNOW_CAPTURE_BACKEND_AUTO;
    uint8_t pixelFormat = SNOW_CAPTURE_PIXEL_FORMAT_RGBA8;
    SnowCaptureFrameLease frame;
    uint32_t displayId = 1;
};

struct SnowCaptureCancellationTokenImpl {
    std::atomic<bool> canceled{false};
};

struct SnowCaptureCursorSnapshotImpl {
    uint8_t pixel = 0;
};

namespace {
int created = 0;
int destroyed = 0;
int captured = 0;
int publishedLayouts = 0;
int layoutRefreshes = 0;
uint32_t actualDisplayId = 1;
std::optional<uint32_t> refreshedDisplayId;
#ifdef Q_OS_MACOS
bool failDisplayQuery = false;
bool emptyDisplayList = false;
bool reverseDisplayOrder = false;
#endif
int preparations = 0;
bool failLayoutRefresh = false;
int leases = 0;
bool failCreation = false;
bool failCapture = false;
bool failPreparation = false;
bool failReset = false;
thread_local const char* lastError = "injected native capture failure";
bool invalidLayout = false;
uint8_t preparedBackend = SNOW_CAPTURE_BACKEND_AUTO;
uint8_t refreshedBackend = SNOW_CAPTURE_BACKEND_AUTO;
std::optional<uint8_t> secondDisplayBackend;
uint8_t displayAutoBackend = SNOW_CAPTURE_BACKEND_GDI;
uint32_t capturedFlags = 0;
QVector<std::uint32_t> capturedWindowIds;
std::atomic<uint8_t> liveCursorPixel{71};
std::atomic<int> cursorSnapshots{0};
std::atomic<int> cursorCompositions{0};
bool failCursorSnapshot = false;
bool failCursorComposition = false;
bool blockCapture = false;
QSemaphore captureEntered;
QSemaphore resumeCapture;
bool blockSessionDestroy = false;
QSemaphore sessionDestroyEntered;
QSemaphore resumeSessionDestroy;

void require(bool condition, const char* message) {
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

void setMode(const char* mode) {
    require(snow_shot::storage::ScreenshotSettings().setApiMode(QString::fromLatin1(mode)),
            "failed to update screenshot API mode");
}

ScreenshotCaptureResult
capture(ScreenshotCaptureWorker& worker, bool restoreColors = false, bool captureCursor = false,
        std::shared_ptr<SnowCaptureCursorSnapshot> cursorSnapshot = {},
        const QVector<std::uint32_t>& excludedWindowIds = {}, quint64 layoutRevision = 0,
        ScreenshotCapturePurpose purpose = ScreenshotCapturePurpose::Initial) {
    ScreenshotCaptureCoordinator coordinator;
    ScreenshotCaptureResult result;
    bool received = false;
    int layouts = 0;
    quint32 layoutDisplayId = 0;
    const qsizetype displayCount = secondDisplayBackend ? 2 : 1;
    QObject::connect(
        &coordinator, &ScreenshotCaptureCoordinator::layoutReady, &coordinator,
        [&](const ScreenshotCaptureLayout& layout) {
            require(!received && layout.requestId == 42 && layout.generation == 42 &&
                        layout.displays.size() == displayCount,
                    "native layout must be queued before frames with the same request identity");
            layoutDisplayId = layout.displays.first().nativeDisplayId;
            ++layouts;
            ++publishedLayouts;
        });
    QObject::connect(&coordinator, &ScreenshotCaptureCoordinator::captureFinished, &coordinator,
                     [&](const ScreenshotCaptureResult& value) {
                         result = value;
                         received = true;
                     });
    ScreenshotCaptureRequest request;
    request.requestId = 42;
    request.restoreOriginalScreenColors = restoreColors;
    request.captureCursor = captureCursor;
    request.cursorSnapshot = std::move(cursorSnapshot);
    request.excludedWindowIds = excludedWindowIds;
    request.layoutRevision = layoutRevision;
    request.purpose = purpose;
    worker.capture(request, &coordinator, nullptr);
    QCoreApplication::sendPostedEvents(&coordinator);
    require(received && result.requestId == request.requestId &&
                result.layoutRevision == layoutRevision,
            "capture result lost its request or layout revision");
    require(!result.succeeded || layouts == (purpose == ScreenshotCapturePurpose::Initial ? 1 : 0),
            "only an initial capture publishes a layout before the frames");
#ifdef Q_OS_MACOS
    if (result.succeeded && purpose == ScreenshotCapturePurpose::Initial)
        require(result.displays.first().nativeDisplayId == layoutDisplayId,
                "the first frame and published layout must use the same refreshed display ID");
#else
    Q_UNUSED(layoutDisplayId)
#endif
    return result;
}

void recaptureExclusionsReplaceSessionAndDoNotLeak() {
    ScreenshotCaptureWorker worker;
    worker.prepare();
    const int before = created;
    const QVector<std::uint32_t> windows{101, 202};
    require(capture(worker, false, false, {}, windows).succeeded && capturedWindowIds == windows &&
                created == before + 1,
            "recapture must replace a prewarmed session to exclude overlay and toolbar");
    require(capture(worker, false, false, {}, windows).succeeded && created == before + 1,
            "unchanged exclusions must reuse the native capture session");
    const QVector<std::uint32_t> replacedWindows{303, 404};
    require(capture(worker, false, false, {}, replacedWindows).succeeded &&
                capturedWindowIds == replacedWindows,
            "recapture must replace stale native window IDs");
    failCreation = true;
    const int capturesBeforeFailure = captured;
    require(!capture(worker, false, false, {}, windows).succeeded &&
                captured == capturesBeforeFailure,
            "failed exclusion changes must not capture using stale exclusions");
    failCreation = false;
    require(capture(worker, false, false, {}, windows).succeeded && capturedWindowIds == windows,
            "recapture must recover with the requested exclusions");
    require(capture(worker).succeeded && capturedWindowIds.isEmpty(),
            "ordinary capture must clear recapture exclusions");
}

void invalidLayoutDoesNotAcquireFrames() {
    ScreenshotCaptureWorker worker;
    const int before = captured;
    invalidLayout = true;
    require(!capture(worker).succeeded && captured == before,
            "invalid native layout must fail before frame acquisition");
    invalidLayout = false;
    require(capture(worker).succeeded, "valid layout must recover on the next invocation");
}

uint8_t actualBackend(uint8_t preference) {
    return preference == SNOW_CAPTURE_SCREENSHOT_BACKEND_DISPLAY_AUTO ? displayAutoBackend
                                                                      : preference;
}

void requireBackend(ScreenshotCaptureWorker& worker, uint8_t expected) {
    const auto result = capture(worker);
    require(result.succeeded && result.displays.size() == 1, "capture did not return a display");
    require(static_cast<uint8_t>(result.displays.front().backend) == actualBackend(expected),
            "regular screenshot used the previous API mode's backend");
    require(!result.displays.front().image.isNull(), "capture did not retain the frame");
}

uint8_t backendFor(const char* mode) {
    namespace policy = snow_shot::presentation::capture;
    const auto requested = policy::screenshotApiModeFromValue(mode);
    return policy::nativeBackendForNormalScreenshot(requested);
}

#ifdef Q_OS_WIN
void captureLogRecordsActualBackendPerDisplay(const QString& logDirectory) {
    using namespace snow_shot::diagnostics;
    DiagnosticsOptions options;
    options.directories = {logDirectory};
    options.enableCrashCapture = false;
    options.installMessageHandler = false;
    options.mirrorToConsole = false;
    auto& diagnostics = DiagnosticsService::instance();
    require(diagnostics.initialize(options), "capture diagnostics did not initialize");

    setMode("wgc");
    ScreenshotCaptureWorker worker;
    secondDisplayBackend = SNOW_CAPTURE_BACKEND_GDI;
    const auto result = capture(worker);
    secondDisplayBackend.reset();
    require(result.succeeded && result.displays.size() == 2,
            "capture did not return both displays");
    require(diagnostics.flush(), "capture diagnostics did not flush");

    QFile file(diagnostics.status().currentFile);
    require(file.open(QIODevice::ReadOnly), "capture diagnostics log could not be read");
    QJsonObject finished;
    while (!file.atEnd()) {
        const auto event = QJsonDocument::fromJson(file.readLine()).object();
        if (event.value(QStringLiteral("event")) == QStringLiteral("capture.finished")) {
            finished = event.value(QStringLiteral("fields")).toObject();
            break;
        }
    }
    require(finished.value(QStringLiteral("operation")).toString() == QStringLiteral("42") &&
                finished.value(QStringLiteral("preferred_backend")).toInt() ==
                    SNOW_CAPTURE_BACKEND_WGC &&
                finished.value(QStringLiteral("display_backends")).toString() ==
                    QStringLiteral("2,3"),
            "capture log must contain the preferred and actual backend codes in display order");
    file.close();
    diagnostics.shutdown();
}
#endif

void changedModeReplacesPrewarmedSession() {
    setMode("dxgi");
    ScreenshotCaptureWorker worker;
    worker.prepare();
    require(preparedBackend == backendFor("dxgi"), "DXGI session was not prewarmed");
    setMode("gdi");
    requireBackend(worker, backendFor("gdi"));
}

void allModeTransitionsApplyWithoutRestart() {
    const std::array<const char*, 4> modes{"dxgi", "wgc", "gdi", "auto"};
    for (const auto* before : modes) {
        for (const auto* after : modes) {
            setMode(before);
            ScreenshotCaptureWorker worker;
            requireBackend(worker, backendFor(before));
            const int previousCreated = created;
            const int previousDestroyed = destroyed;
            setMode(after);
            requireBackend(worker, backendFor(after));
            const int replacements = backendFor(before) == backendFor(after) ? 0 : 1;
            require(created == previousCreated + replacements &&
                        destroyed == previousDestroyed + replacements,
                    "session reuse must depend on the requested capture policy");
            requireBackend(worker, backendFor(after));
            require(created == previousCreated + replacements,
                    "unchanged API mode discarded the warm capture session");
        }
    }
}

#ifdef Q_OS_WIN
void autoModeKeepsTheSessionWhenTheNativeBackendChanges() {
    setMode("auto");
    ScreenshotCaptureWorker worker;
    worker.prepare();
    require(preparedBackend == SNOW_CAPTURE_SCREENSHOT_BACKEND_DISPLAY_AUTO,
            "Auto must be passed through during prewarming");
    const int previousCreated = created;
    requireBackend(worker, SNOW_CAPTURE_BACKEND_GDI);
    displayAutoBackend = SNOW_CAPTURE_BACKEND_WGC;
    requireBackend(worker, SNOW_CAPTURE_BACKEND_WGC);
    displayAutoBackend = SNOW_CAPTURE_BACKEND_GDI;
    requireBackend(worker, SNOW_CAPTURE_BACKEND_GDI);
    require(created == previousCreated, "native Auto changes must reuse the prewarmed session");
}
#endif

void colorRestorationAppliesAcrossBackendChanges() {
    ScreenshotCaptureWorker worker;
    for (const auto* mode : {"dxgi", "wgc", "gdi", "auto"}) {
        setMode(mode);
        for (const bool restoreColors : {true, false}) {
            require(capture(worker, restoreColors).succeeded, "color restoration capture failed");
            require(((capturedFlags & SNOW_CAPTURE_SCREENSHOT_REQUEST_RESTORE_ORIGINAL_COLORS) !=
                     0) == restoreColors,
                    "API selection must preserve the requested color restoration policy");
        }
    }
}

void cursorCaptureAppliesAcrossBackendChanges() {
    ScreenshotCaptureWorker worker;
    for (const auto* mode : {"dxgi", "wgc", "gdi", "auto"}) {
        setMode(mode);
        for (const bool captureCursor : {false, true}) {
            require(capture(worker, false, captureCursor).succeeded,
                    "cursor policy capture failed");
            require(
                ((capturedFlags & SNOW_CAPTURE_SCREENSHOT_REQUEST_INCLUDE_CURSOR) != 0) == false &&
                    (capturedFlags & SNOW_CAPTURE_SCREENSHOT_REQUEST_RESTORE_ORIGINAL_COLORS) == 0,
                "cursor policy must use its independent native request flag");
        }
    }
}

void preparationAndLayoutRefreshUseCurrentMode() {
    setMode("dxgi");
    ScreenshotCaptureWorker worker;
    worker.prepare();
    setMode("gdi");
    worker.prepare();
    require(preparedBackend == backendFor("gdi"),
            "preparation reused a session with an obsolete backend");
    setMode("wgc");
    worker.refreshLayout(3, {});
    require(refreshedBackend == backendFor("wgc"),
            "layout refresh reused a session with an obsolete backend");
    requireBackend(worker, backendFor("wgc"));
}

void failedReplacementDoesNotCaptureWithOldBackend() {
    setMode("dxgi");
    ScreenshotCaptureWorker worker;
#ifndef Q_OS_MACOS
    requireBackend(worker, backendFor("dxgi"));
#endif
    setMode("gdi");
    const int previousCaptured = captured;
    failCreation = true;
    const auto failed = capture(worker);
    failCreation = false;
    require(!failed.succeeded && !failed.failure.detail.isEmpty() && failed.displays.isEmpty(),
            "failed backend replacement was not reported");
    require(captured == previousCaptured, "failed replacement captured with the stale backend");
    requireBackend(worker, backendFor("gdi"));
}

#ifdef Q_OS_WIN
void displayRecoveryMovesPreparationOffTheHotkey() {
    setMode("gdi");
    ScreenshotCaptureWorker worker;
    const int initialCaptures = captured;
    const int initialPreparations = preparations;
    worker.refreshLayout(8, {});
    require(captured == initialCaptures && preparations == initialPreparations + 1,
            "idle recovery must prepare the backend without sampling the screen");
    int before = layoutRefreshes;
    require(capture(worker, false, false, {}, {}, 8).succeeded && layoutRefreshes == before &&
                captured == initialCaptures + 1,
            "the queued hotkey must use the refreshed layout and acquire its own frame");
    worker.refreshLayout(9, {});
    before = layoutRefreshes;
    const int beforeCapturing = preparations;
    require(capture(worker, false, false, {}, {}, 10).succeeded && layoutRefreshes == before + 1 &&
                preparations == beforeCapturing,
            "a newer display change must force another layout snapshot");
    require(capture(worker, false, false, {}, {}, 10).succeeded && layoutRefreshes == before + 1,
            "successive captures of an applied revision must reuse the session layout");
    require(
        capture(worker, false, false, {}, {}, 10, ScreenshotCapturePurpose::Recapture).succeeded &&
            (capturedFlags & SNOW_CAPTURE_SCREENSHOT_REQUEST_REFRESH_LAYOUT),
        "recapture must force native enumeration even for an already applied revision");
    failLayoutRefresh = true;
    worker.refreshLayout(11, {});
    failLayoutRefresh = false;
    before = layoutRefreshes;
    require(capture(worker, false, false, {}, {}, 11).succeeded && layoutRefreshes == before + 1,
            "failed background enumeration must be retried at capture");
    worker.refreshLayout(12, {});
    setMode("wgc");
    before = layoutRefreshes;
    require(capture(worker, false, false, {}, {}, 12).succeeded && layoutRefreshes == before + 1,
            "a replacement session must not inherit another session's refresh");
    failPreparation = true;
    worker.refreshLayout(13, {});
    failPreparation = false;
    const int oldSessions = created;
    require(capture(worker, false, false, {}, {}, 13).succeeded && created == oldSessions + 1,
            "failed backend recovery must allow capture to create a usable session");
}
#elif defined(Q_OS_MACOS)
void nativeLayoutTracePreservesIdsAndOriginalErrors() {
    const QString temporaryRoot = QFileInfo(QDir::tempPath()).canonicalFilePath();
    QTemporaryDir directory(
        QDir(temporaryRoot).filePath(QStringLiteral("snow-native-trace-XXXXXX")));
    require(directory.isValid(), "native trace directory");
    auto& diagnostics = snow_shot::diagnostics::DiagnosticsService::instance();
    snow_shot::diagnostics::DiagnosticsOptions options;
    options.directories = {directory.path()};
    options.enableCrashCapture = false;
    options.installMessageHandler = false;
    options.mirrorToConsole = false;
    require(diagnostics.initialize(options), "native trace logger initializes");
    ScreenshotCaptureWorker worker;
    actualDisplayId = 43;
    worker.refreshLayout(1, {});
    require(capture(worker, false, false, {}, {}, 1).succeeded, "traced capture succeeds");
    failCapture = true;
    require(!capture(worker, false, false, {}, {}, 1).succeeded,
            "traced native failure is delivered");
    failCapture = false;
    actualDisplayId = 1;
    require(diagnostics.flush(), "native trace flushes");
    QFile log(diagnostics.status().currentFile);
    require(log.open(QIODevice::ReadOnly), "native trace opens");
    bool nativeId = false, systemId = false, originalError = false;
    for (const auto& line : log.readAll().split('\n')) {
        const auto record = QJsonDocument::fromJson(line).object();
        const auto event = record.value(QStringLiteral("event")).toString();
        const auto fields = record.value(QStringLiteral("fields")).toObject();
        nativeId |=
            event == u"capture.native_layout" && fields.value(QStringLiteral("display_id")) == 43;
        systemId |=
            event == u"capture.system_layout" && fields.value(QStringLiteral("display_id")) == 43;
        originalError |=
            event == u"capture.finished" && record.value(QStringLiteral("message")).toString() ==
                                                u"injected native capture failure";
    }
    require(nativeId && systemId && originalError,
            "native and live system IDs and the original failure must survive in the log");
    diagnostics.shutdown();
}

void displayWakeRefreshesLayoutBeforeCapture() {
    ScreenshotCaptureWorker worker;
    worker.prepare();
    const int initialCaptures = captured;
    const int initialRefreshes = layoutRefreshes;
    actualDisplayId = 43; // Same count, dimensions, position and scale; only the ID changes.
    worker.refreshLayout(1, {});
    require(layoutRefreshes == initialRefreshes + 1 && captured == initialCaptures,
            "display wake must refresh the layout without acquiring a frame");
    const auto first = capture(worker, false, false, {}, {}, 1);
    require(first.succeeded && first.displays.first().nativeDisplayId == 43 &&
                layoutRefreshes == initialRefreshes + 1 && captured == initialCaptures + 1,
            "the first capture must use the refreshed layout and acquire its own frame");

    actualDisplayId = 44;
    failLayoutRefresh = true;
    worker.refreshLayout(2, {});
    failLayoutRefresh = false;
    const int refreshesAfterFailure = layoutRefreshes;
    const auto afterFailedRefresh = capture(worker, false, false, {}, {}, 2);
    require(afterFailedRefresh.succeeded &&
                afterFailedRefresh.displays.first().nativeDisplayId == 44 &&
                layoutRefreshes == refreshesAfterFailure + 1 && captured == initialCaptures + 2,
            "failed wake refresh must update the ID before the first and only acquisition");
    const int refreshesBeforeNext = layoutRefreshes;
    require(capture(worker, false, false, {}, {}, 2).succeeded &&
                layoutRefreshes == refreshesBeforeNext && captured == initialCaptures + 3,
            "unchanged revisions must reuse the layout without extra enumeration");
    actualDisplayId = 1;
}

void firstCaptureValidatesAnIdChangedAfterSuccessfulWakeRefresh() {
    ScreenshotCaptureWorker worker;
    worker.prepare();
    actualDisplayId = 2077749241;
    worker.refreshLayout(17, {});
    // December 3/4 failures: same revision, count, size and scale after a successful refresh.
    actualDisplayId = 69734406;
    const int capturesBefore = captured;
    const int refreshesBefore = layoutRefreshes;
    const auto first = capture(worker, false, false, {}, {}, 17);
    require(first.succeeded && first.displays.first().nativeDisplayId == 69734406 &&
                captured == capturesBefore + 1 && layoutRefreshes == refreshesBefore + 1,
            "the first screenshot must publish the current display and acquire exactly one frame");
    const auto next = capture(worker, false, false, {}, {}, 17);
    require(next.succeeded && next.displays.first().nativeDisplayId == 69734406 &&
                layoutRefreshes == refreshesBefore + 1,
            "a validated cache must remain reusable without another native enumeration");
    actualDisplayId = 1;
}

void failedPreflightRefreshPreservesTheErrorWithoutPublishingALayout() {
    ScreenshotCaptureWorker worker;
    worker.prepare();
    actualDisplayId = 69734406;
    failLayoutRefresh = true;
    const int capturesBefore = captured;
    const int layoutsBefore = publishedLayouts;
    const auto failed = capture(worker);
    failLayoutRefresh = false;
    require(!failed.succeeded && failed.displays.isEmpty() && captured == capturesBefore &&
                publishedLayouts == layoutsBefore &&
                failed.failure.kind == snow_shot::CaptureFailure::Kind::Other &&
                failed.failure.detail == QStringLiteral("injected native layout refresh failure"),
            "failed preflight refresh must preserve the native error without pixels or a layout");
    require(capture(worker).succeeded, "a later user request can recover after the native error");
    actualDisplayId = 1;
}

void aStillStaleRefreshDoesNotAcquireFramesOrLoop() {
    ScreenshotCaptureWorker worker;
    worker.prepare();
    actualDisplayId = 2;
    refreshedDisplayId = 1;
    const int capturesBefore = captured;
    const int layoutsBefore = publishedLayouts;
    const int refreshesBefore = layoutRefreshes;
    const auto failed = capture(worker);
    refreshedDisplayId.reset();
    require(!failed.succeeded && failed.displays.isEmpty() && captured == capturesBefore &&
                publishedLayouts == layoutsBefore && layoutRefreshes == refreshesBefore + 1 &&
                failed.failure.failed() &&
                failed.failure.detail.contains(QStringLiteral("Refreshed desktop layout")),
            "an inconsistent refreshed layout must fail without acquiring pixels or looping");
    const auto next = capture(worker);
    require(next.succeeded && next.displays.first().nativeDisplayId == 2,
            "the next user request must validate the layout again");
    actualDisplayId = 1;
}

void unavailableSystemDisplaysDoNotValidateTheCache() {
    ScreenshotCaptureWorker worker;
    worker.prepare();
    for (const bool empty : {false, true}) {
        failDisplayQuery = !empty;
        emptyDisplayList = empty;
        const int capturesBefore = captured;
        const int layoutsBefore = publishedLayouts;
        const int refreshesBefore = layoutRefreshes;
        const auto failed = capture(worker);
        require(!failed.succeeded && failed.displays.isEmpty() && captured == capturesBefore &&
                    publishedLayouts == layoutsBefore && layoutRefreshes == refreshesBefore &&
                    failed.failure.failed() &&
                    failed.failure.detail.contains(QStringLiteral("CGError")),
                "failed or empty system queries must not accept a cache or enumerate blindly");
    }
    failDisplayQuery = false;
    emptyDisplayList = false;
    require(capture(worker).succeeded, "system query failure must not poison the next request");
}

void firstCaptureRechecksExternalDisplayCountAfterWake() {
    ScreenshotCaptureWorker worker;
    worker.refreshLayout(18, {});
    const int capturesBefore = captured;
    const int refreshesBefore = layoutRefreshes;
    secondDisplayBackend = SNOW_CAPTURE_BACKEND_SCREEN_CAPTURE_KIT;
    const auto connected = capture(worker, false, false, {}, {}, 18);
    require(connected.succeeded && connected.displays.size() == 2 &&
                connected.displays.last().nativeDisplayId == 2 && captured == capturesBefore + 1 &&
                layoutRefreshes == refreshesBefore + 1,
            "the first screenshot must include a newly attached display without retrying");
    secondDisplayBackend.reset();
    const auto disconnected = capture(worker, false, false, {}, {}, 18);
    require(disconnected.succeeded && disconnected.displays.size() == 1 &&
                disconnected.displays.first().nativeDisplayId == 1 &&
                captured == capturesBefore + 2 && layoutRefreshes == refreshesBefore + 2,
            "disconnecting the second display must refresh even when the first ID is unchanged");
}

void displayEnumerationOrderDoesNotInvalidateTheCache() {
    ScreenshotCaptureWorker worker;
    secondDisplayBackend = SNOW_CAPTURE_BACKEND_SCREEN_CAPTURE_KIT;
    reverseDisplayOrder = true;
    worker.prepare();
    const int refreshesBefore = layoutRefreshes;
    const auto result = capture(worker);
    reverseDisplayOrder = false;
    secondDisplayBackend.reset();
    require(result.succeeded && result.displays.size() == 2 &&
                result.displays.at(0).nativeDisplayId == 1 &&
                result.displays.at(1).nativeDisplayId == 2 && layoutRefreshes == refreshesBefore,
            "the same display set in a different order must reuse the existing layout");
}
#endif

void modeChangeAfterCaptureFailurePreservesRetainedFrame() {
    setMode("dxgi");
    ScreenshotCaptureWorker worker;
    const auto retained = capture(worker);
    require(retained.succeeded, "initial capture failed");
    failCapture = true;
    require(!capture(worker).succeeded, "native capture failure was not reported");
    failCapture = false;
    setMode("gdi");
    requireBackend(worker, backendFor("gdi"));
    require(retained.displays.front().image.constBits()[0] == 10,
            "replacing a session invalidated an already delivered image");
}

void failedPreparationRebuildsSessionForCapture() {
    ScreenshotCaptureWorker worker;
    const int before = created;
    failPreparation = true;
    worker.prepare();
    failPreparation = false;
    require(capture(worker).succeeded && created == before + 2,
            "capture must replace the session after failed preparation");
}

void failedResetRebuildsSessionForNextCapture() {
    ScreenshotCaptureWorker worker;
    require(capture(worker).succeeded, "initial capture failed");
    const int before = created;
    const int beforeCapture = captured;
    failCapture = true;
    failReset = true;
    const auto failed = capture(worker);
    failCapture = false;
    failReset = false;
    require(!failed.succeeded &&
                failed.failure.detail == QStringLiteral("injected native capture failure") &&
                created == before && captured == beforeCapture + 1,
            "failed capture must report its original error and finish the request");
    require(capture(worker).succeeded && created == before + 1,
            "next capture must replace the session that failed to reset");
    require(capture(worker).succeeded && created == before + 1,
            "a recovered session must be reusable");
}

void failedCaptureIsReportedBeforeSessionTeardownCompletes() {
    ScreenshotCaptureCoordinator coordinator;
    ScreenshotCaptureResult result;
    QObject::connect(&coordinator, &ScreenshotCaptureCoordinator::captureFinished, &coordinator,
                     [&](const ScreenshotCaptureResult& value) { result = value; });

    ScreenshotCaptureRequest request;
    request.requestId = 92;
    request.purpose = ScreenshotCapturePurpose::Recapture;
    failCapture = true;
    failReset = true;
    blockSessionDestroy = true;
    coordinator.captureAsync(request);
    require(sessionDestroyEntered.tryAcquire(1, 3000), "session did not reach teardown");
    QCoreApplication::sendPostedEvents(&coordinator);
    resumeSessionDestroy.release();
    coordinator.shutdown();
    blockSessionDestroy = false;
    failReset = false;
    failCapture = false;

    require(result.requestId == request.requestId && result.purpose == request.purpose &&
                !result.succeeded &&
                result.failure.detail == QStringLiteral("injected native capture failure"),
            "the original capture failure must reach the coordinator while teardown is blocked");
}

#if defined(Q_OS_WIN) || defined(_WIN32)
void captureOwnsCursorBeforeDispatch(ScreenshotCapturePurpose purpose, bool cancel) {
    setMode("dxgi");
    ScreenshotCaptureResult result;
    bool received = false;
    const int compositionsBefore = cursorCompositions;
    {
        ScreenshotCaptureCoordinator coordinator;
        QEventLoop loop;
        QObject::connect(&coordinator, &ScreenshotCaptureCoordinator::captureFinished, &loop,
                         [&](const ScreenshotCaptureResult& value) {
                             result = value;
                             received = true;
                             loop.quit();
                         });
        ScreenshotCaptureRequest request;
        request.requestId = 91;
        request.purpose = purpose;
        request.captureCursor = true;
        QSemaphore fenceEntered;
        QSemaphore finishFence;
        const auto* guiThread = QThread::currentThread();
        request.beforeAcquisition = [&] {
            require(QThread::currentThread() != guiThread,
                    "composition wait ran on the GUI thread");
            fenceEntered.release();
            finishFence.acquire();
        };
        liveCursorPixel = 71;
        blockCapture = true;
        coordinator.captureAsync(request);
        require(fenceEntered.tryAcquire(1, 3000) && !captureEntered.tryAcquire(),
                "input must remain available while acquisition waits for hidden windows");
        finishFence.release();
        require(cursorSnapshots == 1, "capture must own its cursor before returning to the UI");
        require(captureEntered.tryAcquire(1, 3000), "capture worker did not reach the barrier");
        require((capturedFlags & SNOW_CAPTURE_SCREENSHOT_REQUEST_INCLUDE_CURSOR) == 0,
                "snapshot capture must disable backend cursor composition");
        // Simulate a cursor change while desktop capture is still running.
        liveCursorPixel = 29;
        if (cancel) {
            coordinator.cancelActiveCapture();
        }
        resumeCapture.release();
        QTimer::singleShot(3000, &loop, &QEventLoop::quit);
        loop.exec();
        coordinator.shutdown();
        blockCapture = false;
    }
    require(received && result.requestId == 91 && result.purpose == purpose,
            "asynchronous capture must deliver its original identity");
    require(cursorSnapshots == 0, "completion and cancellation must release the owned cursor");
    if (cancel) {
        require(!result.succeeded && cursorCompositions == compositionsBefore,
                "canceled capture must not composite a cursor or publish an image");
    } else {
        require(result.succeeded && result.displays.front().image.constBits()[0] == 10 &&
                    result.displays.front().cursorPatch.constBits()[0] == 71 &&
                    result.cursorAvailable && cursorCompositions == compositionsBefore + 1,
                "capture must use the saved cursor, never the cursor changed during capture");
    }
}

void cursorSnapshotFailureStillCapturesCleanImage() {
    for (const auto purpose :
         {ScreenshotCapturePurpose::Initial, ScreenshotCapturePurpose::Recapture}) {
        ScreenshotCaptureCoordinator coordinator;
        QEventLoop loop;
        ScreenshotCaptureResult capturedResult;
        bool received = false;
        QObject::connect(&coordinator, &ScreenshotCaptureCoordinator::captureFinished, &loop,
                         [&](const ScreenshotCaptureResult& result) {
                             capturedResult = result;
                             received = true;
                             loop.quit();
                         });
        ScreenshotCaptureRequest request;
        request.purpose = purpose;
        request.captureCursor = true;
        failCursorSnapshot = true;
        coordinator.captureAsync(request);
        failCursorSnapshot = false;
        QTimer::singleShot(3000, &loop, &QEventLoop::quit);
        loop.exec();
        coordinator.shutdown();
        require(received && capturedResult.succeeded && !capturedResult.cursorAvailable &&
                    capturedResult.displays.front().image.constBits()[0] == 10 &&
                    cursorSnapshots == 0,
                "missing cursor data must preserve clean capture without backend substitution");
    }
}

#endif

void cursorCompositionFailureStillPublishesCleanImage() {
    ScreenshotCaptureWorker worker;
    auto snapshot = std::shared_ptr<SnowCaptureCursorSnapshot>(
        snow_capture_cursor_snapshot_create(), snow_capture_cursor_snapshot_destroy);
    failCursorComposition = true;
    const auto failed = capture(worker, false, true, snapshot);
    require(failed.succeeded && !failed.cursorAvailable &&
                failed.displays.front().image.constBits()[0] == 10,
            "failed patch generation must preserve the clean screenshot");
    const auto disabled = capture(worker, false, false, snapshot);
    require(disabled.succeeded && disabled.displays.front().image.constBits()[0] == 10,
            "disabled cursor capture must ignore an attached snapshot");
    failCursorComposition = false;
}
} // namespace

// Substitute only the native API; settings, policy, worker, and result delivery are production
// code.
extern "C" {
#ifdef Q_OS_MACOS
CGError CGGetActiveDisplayList(uint32_t capacity, CGDirectDisplayID* displays, uint32_t* count) {
    if (failDisplayQuery) {
        *count = 0;
        return kCGErrorFailure;
    }
    const uint32_t available = emptyDisplayList ? 0 : secondDisplayBackend ? 2 : 1;
    *count = std::min(capacity, available);
    for (uint32_t index = 0; index < *count; ++index)
        displays[index] = actualDisplayId + (reverseDisplayOrder ? *count - 1 - index : index);
    return kCGErrorSuccess;
}
#endif
SnowCaptureDesktopLayout*
snow_capture_desktop_session_layout_snapshot(SnowCaptureDesktopSession* session, uint8_t refresh) {
    if (refresh && !snow_capture_desktop_session_refresh_layout(session))
        return nullptr;
    return new SnowCaptureDesktopLayout{session->cachedDisplayId, session->cachedDisplayCount};
}
void snow_capture_desktop_layout_destroy(SnowCaptureDesktopLayout* layout) {
    delete layout;
}
size_t snow_capture_desktop_layout_count(const SnowCaptureDesktopLayout* layout) {
    return layout->displayCount;
}
uint8_t snow_capture_desktop_layout_display(const SnowCaptureDesktopLayout* layout, size_t index,
                                            SnowCaptureDisplayDescriptor* d) {
    d->stable_id = "test";
    d->name = "test";
    d->x = static_cast<double>(index);
    d->y = 0;
    d->width = 1;
    d->height = 1;
    d->pixel_width = 1;
    d->pixel_height = 1;
    d->backing_scale = invalidLayout ? 0 : 1;
#ifdef Q_OS_MACOS
    d->coordinate_space = 1;
    d->display_id = layout->displayId + static_cast<uint32_t>(index);
#endif
    return 1;
}
SnowCaptureScreenshotResult*
snow_capture_desktop_session_capture_with_layout(SnowCaptureDesktopSession* session,
                                                 const SnowCaptureScreenshotRequest* request,
                                                 const SnowCaptureDesktopLayout* layout) {
    auto* result = snow_capture_desktop_session_capture(session, request);
    if (result)
        result->displayId = layout->displayId;
    return result;
}

SnowCaptureDesktopSession*
snow_capture_desktop_session_create(const SnowCaptureDesktopSessionConfig* config) {
#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
    require(config->pixel_format == SNOW_CAPTURE_PIXEL_FORMAT_BGRA8,
            "desktop capture should request the native byte order");
#endif
    if (failCreation) {
        return nullptr;
    }
    ++created;
    auto* session = new SnowCaptureDesktopSession{*config, false, {}};
    session->cachedDisplayCount = secondDisplayBackend ? 2 : 1;
    for (size_t index = 0; index < config->exclusions.window_count; ++index) {
        session->excludedWindowIds.push_back(config->exclusions.windows[index]);
    }
    return session;
}

void snow_capture_desktop_session_destroy(SnowCaptureDesktopSession* session) {
    if (blockSessionDestroy) {
        sessionDestroyEntered.release();
        resumeSessionDestroy.acquire();
    }
    ++destroyed;
    delete session;
}

uint8_t snow_capture_desktop_session_prepare(SnowCaptureDesktopSession* session) {
    ++preparations;
    preparedBackend = session->config.capture_backend;
    if (failPreparation) {
        lastError = "injected native preparation failure";
        return 0;
    }
    session->prepared = true;
    return 1;
}

uint8_t snow_capture_desktop_session_state(SnowCaptureDesktopSession* session,
                                           SnowCaptureDesktopSessionState* state) {
    *state = {};
    state->prepared = session->prepared ? 1 : 0;
    return 1;
}

uint8_t snow_capture_desktop_session_refresh_layout(SnowCaptureDesktopSession* session) {
    ++layoutRefreshes;
    refreshedBackend = session->config.capture_backend;
    if (failLayoutRefresh) {
        lastError = "injected native layout refresh failure";
        return 0;
    }
    session->cachedDisplayId = refreshedDisplayId.value_or(actualDisplayId);
    session->cachedDisplayCount = secondDisplayBackend ? 2 : 1;
    return 1;
}

#ifdef Q_OS_WIN
uint8_t
snow_capture_desktop_session_refresh_layout_for_capture(SnowCaptureDesktopSession* session) {
    return snow_capture_desktop_session_refresh_layout(session);
}
#endif

uint8_t snow_capture_desktop_session_recover(SnowCaptureDesktopSession* session) {
    return snow_capture_desktop_session_refresh_layout(session) &&
           snow_capture_desktop_session_prepare(session);
}

uint8_t snow_capture_desktop_session_reset_to_prepared(SnowCaptureDesktopSession* session) {
    if (failReset) {
        lastError = "injected native reset failure";
        return 0;
    }
    session->prepared = true;
    return 1;
}

SnowCaptureScreenshotResult*
snow_capture_desktop_session_capture(SnowCaptureDesktopSession* session,
                                     const SnowCaptureScreenshotRequest* request) {
    capturedFlags = request->flags;
    capturedWindowIds = session->excludedWindowIds;
    ++captured;
    lastError = "injected native capture failure";
    if (blockCapture) {
        captureEntered.release();
        resumeCapture.acquire();
    }
    if (failCapture ||
        (request->cancellation_token != nullptr && request->cancellation_token->canceled)) {
        return nullptr;
    }
    return new SnowCaptureScreenshotResult{actualBackend(session->config.capture_backend),
                                           session->config.pixel_format,
                                           {},
                                           session->cachedDisplayId};
}

SnowCaptureCursorSnapshot* snow_capture_cursor_snapshot_create() {
    if (failCursorSnapshot) {
        return nullptr;
    }
    ++cursorSnapshots;
    return new SnowCaptureCursorSnapshot{liveCursorPixel.load()};
}

void snow_capture_cursor_snapshot_destroy(SnowCaptureCursorSnapshot* snapshot) {
    if (snapshot != nullptr) {
        --cursorSnapshots;
        delete snapshot;
    }
}

uint8_t snow_capture_screenshot_result_composite_cursor(SnowCaptureScreenshotResult* result,
                                                        const SnowCaptureCursorSnapshot* snapshot) {
    if (failCursorComposition) {
        return 0;
    }
    ++cursorCompositions;
    (*result->frame.pixels)[0] = snapshot->pixel;
    return 1;
}

uint8_t snow_capture_screenshot_result_cursor_patch(const SnowCaptureScreenshotResult* result,
                                                    const SnowCaptureCursorSnapshot* snapshot,
                                                    size_t index, SnowCaptureFrameInfo* info,
                                                    SnowCaptureFrameLease** lease) {
    *lease = nullptr;
    if (failCursorComposition)
        return 0;
    ++cursorCompositions;
    ++leases;
    *lease = new SnowCaptureFrameLease;
    (*(*lease)->pixels)[0] = snapshot->pixel;
    snow_capture_screenshot_result_display_info(result, index, info);
    info->rgba_bytes = (*lease)->pixels->data();
    return 1;
}

size_t snow_capture_screenshot_result_display_count(const SnowCaptureScreenshotResult*) {
    return secondDisplayBackend ? 2 : 1;
}

uint8_t snow_capture_screenshot_result_display_info(const SnowCaptureScreenshotResult* result,
                                                    size_t index, SnowCaptureFrameInfo* info) {
    *info = {};
    info->x = static_cast<int32_t>(index);
    info->width = 1;
    info->height = 1;
    info->stride_bytes = 4;
    info->rgba_bytes = result->frame.pixels->data();
    info->rgba_len = result->frame.pixels->size();
    info->backend_kind =
        index == 1 ? secondDisplayBackend.value_or(result->backend) : result->backend;
    info->pixel_format = result->pixelFormat;
    return 1;
}

uint8_t snow_capture_screenshot_result_display_geometry(const SnowCaptureScreenshotResult* result,
                                                        size_t index,
                                                        SnowCaptureFrameGeometry* geometry) {
    geometry->coordinate_space = 1;
    geometry->display_id = result ? result->displayId + static_cast<uint32_t>(index)
                                  : static_cast<uint32_t>(index + 1);
    geometry->x = static_cast<double>(index);
    geometry->y = 0;
    geometry->width = 1;
    geometry->height = 1;
    geometry->backing_scale = 1;
    return 1;
}
uint8_t snow_capture_screenshot_result_focused_window_geometry(const SnowCaptureScreenshotResult*,
                                                               SnowCaptureFrameGeometry* geometry) {
    return snow_capture_screenshot_result_display_geometry(nullptr, 0, geometry);
}

SnowCaptureFrameLease*
snow_capture_screenshot_result_display_retain(const SnowCaptureScreenshotResult* result, size_t) {
    ++leases;
    return new SnowCaptureFrameLease(result->frame);
}

void snow_capture_frame_lease_release(SnowCaptureFrameLease* lease) {
    --leases;
    delete lease;
}

void snow_capture_screenshot_result_destroy(SnowCaptureScreenshotResult* result) {
    delete result;
}

const char* snow_capture_last_error_message() {
    return lastError;
}

SnowCaptureErrorStatus snow_capture_last_error_status() {
    return SNOW_CAPTURE_ERROR_OTHER;
}

SnowCaptureCancellationToken* snow_capture_cancellation_token_create() {
    return new SnowCaptureCancellationToken;
}
void snow_capture_cancellation_token_cancel(SnowCaptureCancellationToken* token) {
    token->canceled = true;
}
void snow_capture_cancellation_token_destroy(SnowCaptureCancellationToken* token) {
    delete token;
}
} // extern "C"

int main(int argc, char** argv) {
    QCoreApplication application(argc, argv);
    QTemporaryDir temporary;
    require(temporary.isValid(), "failed to create isolated settings directory");
    auto& storage = snow_shot::storage::ApplicationStorage::instance();
    static_cast<void>(storage.initialize({temporary.filePath(QStringLiteral("bin")),
                                          temporary.filePath(QStringLiteral("data")), 60000}));
#ifdef Q_OS_WIN
    captureLogRecordsActualBackendPerDisplay(temporary.filePath(QStringLiteral("logs")));
    autoModeKeepsTheSessionWhenTheNativeBackendChanges();
#endif
    recaptureExclusionsReplaceSessionAndDoNotLeak();
    invalidLayoutDoesNotAcquireFrames();
    changedModeReplacesPrewarmedSession();
    allModeTransitionsApplyWithoutRestart();
    colorRestorationAppliesAcrossBackendChanges();
    cursorCaptureAppliesAcrossBackendChanges();
    preparationAndLayoutRefreshUseCurrentMode();
#ifdef Q_OS_WIN
    displayRecoveryMovesPreparationOffTheHotkey();
#elif defined(Q_OS_MACOS)
    nativeLayoutTracePreservesIdsAndOriginalErrors();
    displayWakeRefreshesLayoutBeforeCapture();
    firstCaptureValidatesAnIdChangedAfterSuccessfulWakeRefresh();
    failedPreflightRefreshPreservesTheErrorWithoutPublishingALayout();
    aStillStaleRefreshDoesNotAcquireFramesOrLoop();
    unavailableSystemDisplaysDoNotValidateTheCache();
    firstCaptureRechecksExternalDisplayCountAfterWake();
    displayEnumerationOrderDoesNotInvalidateTheCache();
#endif
    failedReplacementDoesNotCaptureWithOldBackend();
    modeChangeAfterCaptureFailurePreservesRetainedFrame();
    failedPreparationRebuildsSessionForCapture();
    failedResetRebuildsSessionForNextCapture();
    failedCaptureIsReportedBeforeSessionTeardownCompletes();
#if defined(Q_OS_WIN) || defined(_WIN32)
    captureOwnsCursorBeforeDispatch(ScreenshotCapturePurpose::Initial, false);
    captureOwnsCursorBeforeDispatch(ScreenshotCapturePurpose::Initial, true);
    captureOwnsCursorBeforeDispatch(ScreenshotCapturePurpose::Recapture, false);
    captureOwnsCursorBeforeDispatch(ScreenshotCapturePurpose::Recapture, true);
    cursorSnapshotFailureStillCapturesCleanImage();
#endif
    cursorCompositionFailureStillPublishesCleanImage();
    require(cursorSnapshots == 0, "worker leaked a cursor snapshot");
    require(created == destroyed, "worker leaked a native capture session");
    require(leases == 0, "worker leaked a native frame lease");
    storage.shutdown();
    return 0;
}
