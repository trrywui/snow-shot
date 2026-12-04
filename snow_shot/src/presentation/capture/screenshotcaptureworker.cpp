#include "snow_shot/runtime/runtimeactivitytracker.h"
#include "screenshotcaptureworker.h"
#include "snow_shot/diagnostics/diagnostics.h"
#include "captureframeimage.h"
#include "captureframegeometry.h"

#include "screenshotcaptureperfinstrumentation.h"
#include "snow_shot/presentation/screenshotcapturecoordinator.h"
#include "snow_shot/presentation/capture/screenshotcapturepolicy.h"
#include "snow_shot/storage/settingsadapters.h"

#include "snow_capture.h"

#include <QElapsedTimer>
#include <QDebug>
#include <QImage>
#include <QMetaObject>
#include <QStringList>

#ifdef Q_OS_MACOS
#include <CoreGraphics/CGDirectDisplay.h>
#include <QSet>
#include <array>
#endif

#include <limits>
#include <algorithm>
#include <cmath>
#include <utility>

namespace {
using snow_shot::presentation::capture::imageFromFrameLease;
using snow_shot::presentation::capture::validFrameInfo;

ScreenshotCaptureBackend backendFromNative(std::uint8_t backend) {
    switch (backend) {
    case SNOW_CAPTURE_BACKEND_DXGI:
        return ScreenshotCaptureBackend::Dxgi;
    case SNOW_CAPTURE_BACKEND_WGC:
        return ScreenshotCaptureBackend::WindowsGraphicsCapture;
    case SNOW_CAPTURE_BACKEND_SCREEN_CAPTURE_KIT:
        return ScreenshotCaptureBackend::ScreenCaptureKit;
    case SNOW_CAPTURE_BACKEND_GDI:
        return ScreenshotCaptureBackend::Gdi;
    default:
        return ScreenshotCaptureBackend::Auto;
    }
}

QString nativeCaptureError(const char* fallback) {
    const char* message = snow_capture_last_error_message();
    return QString::fromUtf8(message != nullptr && *message != '\0' ? message : fallback);
}

#ifdef Q_OS_MACOS
bool layoutMatchesActiveDisplays(const SnowCaptureDesktopLayout* layout, quint64 requestId,
                                 QString& error) {
    std::array<CGDirectDisplayID, 128> displayIds{};
    uint32_t count = 0;
    const CGError status =
        CGGetActiveDisplayList(static_cast<uint32_t>(displayIds.size()), displayIds.data(), &count);
    if (status != kCGErrorSuccess || count == 0 || count > displayIds.size()) {
        error = QStringLiteral("Failed to query active macOS displays (CGError %1, count %2)")
                    .arg(static_cast<int>(status))
                    .arg(count);
        return false;
    }
    QSet<CGDirectDisplayID> active;
    for (uint32_t index = 0; index < count; ++index) {
        active.insert(displayIds[index]);
        snow_shot::diagnostics::logEvent(
            QStringLiteral("snow_shot.capture_trace"), QStringLiteral("capture.system_layout"),
            {{QStringLiteral("operation"), QString::number(requestId)},
             {QStringLiteral("display_index"), static_cast<qint64>(index)},
             {QStringLiteral("display_id"), static_cast<qint64>(displayIds[index])}});
    }
    const size_t cachedCount = snow_capture_desktop_layout_count(layout);
    if (cachedCount != count) {
        snow_shot::diagnostics::logEvent(
            QStringLiteral("snow_shot.capture_trace"), QStringLiteral("capture.layout_invalidated"),
            {{QStringLiteral("operation"), QString::number(requestId)},
             {QStringLiteral("reason"), QStringLiteral("active_display_count_changed")},
             {QStringLiteral("native_count"), static_cast<qint64>(cachedCount)},
             {QStringLiteral("count"), static_cast<qint64>(count)}});
        return false;
    }
    for (size_t index = 0; index < cachedCount; ++index) {
        SnowCaptureDisplayDescriptor display{};
        display.version = 1;
        display.struct_size = sizeof(display);
        if (!snow_capture_desktop_layout_display(layout, index, &display)) {
            error = QStringLiteral("Invalid desktop layout snapshot");
            return false;
        }
        if (!active.remove(display.display_id)) {
            snow_shot::diagnostics::logEvent(
                QStringLiteral("snow_shot.capture_trace"),
                QStringLiteral("capture.layout_invalidated"),
                {{QStringLiteral("operation"), QString::number(requestId)},
                 {QStringLiteral("reason"), QStringLiteral("active_display_ids_changed")},
                 {QStringLiteral("display_id"), static_cast<qint64>(display.display_id)}});
            return false;
        }
    }
    return active.isEmpty();
}
#endif
} // namespace

ScreenshotCaptureWorker::~ScreenshotCaptureWorker() {
    if (m_session != nullptr) {
        snow_capture_desktop_session_destroy(m_session);
        m_session = nullptr;
    }
}

void ScreenshotCaptureWorker::prepare(quint64 requestId,
                                      const QPointer<ScreenshotCaptureCoordinator>& coordinator) {
    const bool ok = prepareSessionIfNeeded();
    postPrepared(requestId, coordinator, ok);
}

bool ScreenshotCaptureWorker::applyLayoutRevision(quint64 revision) {
#ifdef Q_OS_WIN
    const bool ok = snow_capture_desktop_session_recover(m_session) != 0;
    if (!ok)
        snow_capture_desktop_session_destroy(std::exchange(m_session, nullptr));
#else
    const bool ok = snow_capture_desktop_session_refresh_layout(m_session) != 0;
#endif
    if (ok)
        m_layoutRevision = revision;
    return ok;
}

void ScreenshotCaptureWorker::refreshLayout(
    quint64 requestId, const QPointer<ScreenshotCaptureCoordinator>& coordinator) {
    QElapsedTimer timer;
    timer.start();
    const bool ok = ensureSession() && applyLayoutRevision(requestId);
    const QString error = ok ? QString{} : nativeCaptureError("Failed to refresh desktop layout");
    snow_shot::diagnostics::DiagnosticsService::instance().record(
        ok ? QtInfoMsg : QtWarningMsg, QStringLiteral("snow_shot.capture_trace"),
        QStringLiteral("capture.layout_refresh_finished"), error,
        {{QStringLiteral("refresh_id"), QString::number(requestId)},
         {QStringLiteral("duration_ms"), timer.elapsed()},
         {QStringLiteral("outcome"), ok ? QStringLiteral("succeeded") : QStringLiteral("failed")}});
    if (!coordinator.isNull()) {
        QMetaObject::invokeMethod(
            coordinator, snow_shot::runtime::trackRuntimeWork([coordinator, requestId, ok]() {
                if (!coordinator.isNull()) {
                    emit coordinator->layoutRefreshed(requestId, ok);
                }
            }),
            Qt::QueuedConnection);
    }
}

void ScreenshotCaptureWorker::capture(const ScreenshotCaptureRequest& request,
                                      const QPointer<ScreenshotCaptureCoordinator>& coordinator,
                                      SnowCaptureCancellationToken* cancellationToken) {
    SNOW_SHOT_CAPTURE_PERF_MILESTONE("capture.worker_entry");
    snow_shot::diagnostics::logEvent(
        QStringLiteral("snow_shot.capture_trace"), QStringLiteral("capture.worker_entered"),
        {{QStringLiteral("operation"), QString::number(request.requestId)},
         {QStringLiteral("refresh_id"), QString::number(request.layoutRevision)}});
    ScreenshotCaptureResult captureResult;
    captureResult.requestId = request.requestId;
    captureResult.layoutRevision = request.layoutRevision;
    captureResult.purpose = request.purpose;
    if (!ensureSession(request.excludedWindowIds)) {
        captureResult.errorMessage = nativeCaptureError("Failed to create desktop capture session");
        postCaptureResult(coordinator, std::move(captureResult));
        return;
    }
    SNOW_SHOT_CAPTURE_PERF_MILESTONE("capture.session_ready");
    const bool revisionChanged = request.layoutRevision != m_layoutRevision;
    if (revisionChanged && !applyLayoutRevision(request.layoutRevision)) {
        captureResult.errorMessage = nativeCaptureError("Failed to snapshot desktop layout");
        postCaptureResult(coordinator, std::move(captureResult));
        return;
    }

    std::unique_ptr<SnowCaptureDesktopLayout, decltype(&snow_capture_desktop_layout_destroy)>
        layout(nullptr, snow_capture_desktop_layout_destroy);
    if (request.purpose == ScreenshotCapturePurpose::Initial) {
        SNOW_SHOT_CAPTURE_PERF_SCOPE("capture.layout_snapshot");
        QElapsedTimer timer;
        timer.start();
        layout.reset(snow_capture_desktop_session_layout_snapshot(m_session, 0));
        bool refreshedForDisplayChange = false;
#ifdef Q_OS_MACOS
        // A successful wake refresh can retain a temporary display ID. Validate at use time,
        // before publishing a layout or acquiring pixels; keep this user request intact.
        if (layout && !layoutMatchesActiveDisplays(layout.get(), request.requestId,
                                                   captureResult.errorMessage)) {
            if (captureResult.errorMessage.isEmpty()) {
                refreshedForDisplayChange = true;
                layout.reset(snow_capture_desktop_session_layout_snapshot(m_session, 1));
                if (layout &&
                    !layoutMatchesActiveDisplays(layout.get(), request.requestId,
                                                 captureResult.errorMessage) &&
                    captureResult.errorMessage.isEmpty()) {
                    captureResult.errorMessage = QStringLiteral(
                        "Refreshed desktop layout does not match active macOS displays");
                }
            }
            if (!captureResult.errorMessage.isEmpty()) {
                postCaptureResult(coordinator, std::move(captureResult));
                return;
            }
        }
#endif
        snow_shot::diagnostics::logEvent(
            QStringLiteral("snow_shot.capture_trace"), QStringLiteral("capture.layout_snapshot"),
            {{QStringLiteral("operation"), QString::number(request.requestId)},
             {QStringLiteral("refresh_id"), QString::number(request.layoutRevision)},
             {QStringLiteral("duration_ms"), timer.elapsed()},
             {QStringLiteral("layout_source"),
              refreshedForDisplayChange ? QStringLiteral("active_display_refresh")
              : revisionChanged         ? QStringLiteral("revision_refresh")
                                        : QStringLiteral("cache_reuse")},
             {QStringLiteral("outcome"),
              layout ? QStringLiteral("succeeded") : QStringLiteral("failed")}});
        if (!layout) {
            captureResult.errorMessage = nativeCaptureError("Failed to snapshot desktop layout");
            postCaptureResult(coordinator, std::move(captureResult));
            return;
        }
        ScreenshotCaptureLayout prepared;
        prepared.requestId = request.requestId;
        prepared.generation = request.requestId;
        const size_t displayCount = snow_capture_desktop_layout_count(layout.get());
        bool validLayout = displayCount > 0 && displayCount <= 128;
        for (size_t i = 0; validLayout && i < displayCount; ++i) {
            SnowCaptureDisplayDescriptor d{};
            d.version = 1;
            d.struct_size = sizeof(d);
            if (!snow_capture_desktop_layout_display(layout.get(), i, &d) || !std::isfinite(d.x) ||
                !std::isfinite(d.y) || !std::isfinite(d.width) || !std::isfinite(d.height) ||
                !std::isfinite(d.backing_scale) || d.backing_scale <= 0 || d.coordinate_space > 1 ||
                d.width < 1 || d.height < 1 || d.width > std::numeric_limits<int>::max() ||
                d.height > std::numeric_limits<int>::max() ||
                d.x < std::numeric_limits<int>::min() || d.y < std::numeric_limits<int>::min() ||
                d.x + std::max(d.width, static_cast<double>(d.pixel_width)) >
                    std::numeric_limits<int>::max() ||
                d.y + std::max(d.height, static_cast<double>(d.pixel_height)) >
                    std::numeric_limits<int>::max() ||
                d.pixel_width == 0 || d.pixel_height == 0 ||
                d.pixel_width > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
                d.pixel_height > static_cast<uint32_t>(std::numeric_limits<int>::max())) {
                validLayout = false;
                break;
            }
            CapturedDisplayModel display;
            display.stableId = QString::fromUtf8(d.stable_id);
            display.name = QString::fromUtf8(d.name);
            display.nativeDisplayId = d.display_id;
            display.physicalRect = QRect(qRound(d.x), qRound(d.y), static_cast<int>(d.pixel_width),
                                         static_cast<int>(d.pixel_height));
            display.canvasUsesPoints = d.coordinate_space == 1;
            if (display.canvasUsesPoints) {
                display.capturedLogicalRect =
                    QRect(qRound(d.x), qRound(d.y), qRound(d.width), qRound(d.height));
                display.backingScale = d.backing_scale;
            }
            display.primary = d.is_primary != 0;
            display.active = true;
            snow_shot::diagnostics::logEvent(
                QStringLiteral("snow_shot.capture_trace"), QStringLiteral("capture.native_layout"),
                {{QStringLiteral("operation"), QString::number(request.requestId)},
                 {QStringLiteral("display_index"), static_cast<qint64>(i)},
                 {QStringLiteral("display_id"), static_cast<qint64>(d.display_id)},
                 {QStringLiteral("x"), d.x},
                 {QStringLiteral("y"), d.y},
                 {QStringLiteral("width"), d.width},
                 {QStringLiteral("height"), d.height},
                 {QStringLiteral("scale"), d.backing_scale}});
            prepared.displays.push_back(std::move(display));
        }
        if (!validLayout) {
            captureResult.errorMessage = QStringLiteral("Invalid desktop layout snapshot");
            postCaptureResult(coordinator, std::move(captureResult));
            return;
        }
        SNOW_SHOT_CAPTURE_PERF_MILESTONE("capture.layout_ready");
        QMetaObject::invokeMethod(
            coordinator,
            snow_shot::runtime::trackRuntimeWork([coordinator, prepared = std::move(prepared)]() {
                if (coordinator)
                    emit coordinator->layoutReady(prepared);
            }),
            Qt::QueuedConnection);
    }

    SnowCaptureScreenshotRequest nativeRequest{};
    nativeRequest.version = SNOW_CAPTURE_SCREENSHOT_REQUEST_VERSION;
    nativeRequest.struct_size = sizeof(nativeRequest);
    if (request.purpose == ScreenshotCapturePurpose::Recapture && !revisionChanged)
        nativeRequest.flags = SNOW_CAPTURE_SCREENSHOT_REQUEST_REFRESH_LAYOUT;
    if (request.restoreOriginalScreenColors) {
        nativeRequest.flags |= SNOW_CAPTURE_SCREENSHOT_REQUEST_RESTORE_ORIGINAL_COLORS;
    }
    nativeRequest.cancellation_token = cancellationToken;

    if (request.beforeAcquisition)
        request.beforeAcquisition();
    SnowCaptureScreenshotResult* nativeResult = nullptr;
    {
        SNOW_SHOT_CAPTURE_PERF_SCOPE("capture.native_ffi");
        nativeResult = layout ? snow_capture_desktop_session_capture_with_layout(
                                    m_session, &nativeRequest, layout.get())
                              : snow_capture_desktop_session_capture(m_session, &nativeRequest);
    }
    SNOW_SHOT_CAPTURE_PERF_MILESTONE("capture.native_returned");
    snow_shot::diagnostics::logEvent(
        QStringLiteral("snow_shot.capture_trace"), QStringLiteral("capture.native_returned"),
        {{QStringLiteral("operation"), QString::number(request.requestId)},
         {QStringLiteral("outcome"),
          nativeResult ? QStringLiteral("succeeded") : QStringLiteral("failed")}});

    if (nativeResult == nullptr) {
        captureResult.errorMessage = nativeCaptureError("Screenshot capture failed");
        std::unique_ptr<SnowCaptureDesktopSession, decltype(&snow_capture_desktop_session_destroy)>
            retiredSession(nullptr, snow_capture_desktop_session_destroy);
        if (snow_capture_desktop_session_reset_to_prepared(m_session) == 0) {
            qWarning("Failed to reset desktop capture session: %s",
                     qPrintable(nativeCaptureError("Unknown reset error")));
            // A worker can retain its initialization error until the session is recreated.
            retiredSession.reset(std::exchange(m_session, nullptr));
        }
        // Post the failure before teardown can block on the monitor workers.
        postCaptureResult(coordinator, std::move(captureResult));
        return;
    }

    const size_t count = snow_capture_screenshot_result_display_count(nativeResult);
    captureResult.displays.reserve(static_cast<int>(count));
    bool valid = count != 0;
    for (size_t index = 0; index < count; ++index) {
        SnowCaptureFrameInfo info{};
        if (snow_capture_screenshot_result_display_info(nativeResult, index, &info) == 0 ||
            !validFrameInfo(info)) {
            valid = false;
            break;
        }

        SnowCaptureFrameLease* lease =
            snow_capture_screenshot_result_display_retain(nativeResult, index);
        QImage image = imageFromFrameLease(
            lease, info.rgba_bytes, info.rgba_len, info.width, info.height, info.stride_bytes,
            info.pixel_format, snow_shot::presentation::capture::FrameAlphaMode::Opaque);
        if (image.isNull()) {
            valid = false;
            break;
        }

        CapturedDisplayModel display;
        display.stableId = QString::fromUtf8(info.stable_id != nullptr ? info.stable_id : "");
        display.name = QString::fromUtf8(info.name != nullptr ? info.name : "");
        display.physicalRect =
            QRect(info.x, info.y, static_cast<int>(info.width), static_cast<int>(info.height));
#ifdef Q_OS_MACOS
        SnowCaptureFrameGeometry geometry{};
        geometry.version = SNOW_CAPTURE_FRAME_GEOMETRY_VERSION;
        geometry.struct_size = sizeof(geometry);
        if (!snow_capture_screenshot_result_display_geometry(nativeResult, index, &geometry)) {
            valid = false;
            break;
        }
        const auto logicalRect = snow_shot::presentation::capture::logicalFrameRect(geometry);
        if (!logicalRect || geometry.display_id == 0) {
            valid = false;
            break;
        }
        display.capturedLogicalRect = *logicalRect;
        display.physicalRect.moveTopLeft(display.capturedLogicalRect.topLeft());
        display.nativeDisplayId = geometry.display_id;
        display.backingScale = geometry.backing_scale;
        display.canvasUsesPoints = true;
#endif
        display.canvasRect = display.physicalRect;
        display.image = std::move(image);
        if (request.captureCursor && request.cursorSnapshot) {
            SnowCaptureFrameInfo patchInfo{};
            SnowCaptureFrameLease* patchLease = nullptr;
            if (snow_capture_screenshot_result_cursor_patch(
                    nativeResult, request.cursorSnapshot.get(), index, &patchInfo, &patchLease) &&
                patchLease != nullptr) {
                display.cursorPatch = imageFromFrameLease(
                    patchLease, patchInfo.rgba_bytes, patchInfo.rgba_len, patchInfo.width,
                    patchInfo.height, patchInfo.stride_bytes, patchInfo.pixel_format,
                    snow_shot::presentation::capture::FrameAlphaMode::Opaque);
                display.cursorPixelRect =
                    QRect(patchInfo.x, patchInfo.y, static_cast<int>(patchInfo.width),
                          static_cast<int>(patchInfo.height));
                captureResult.cursorAvailable |= !display.cursorPatch.isNull();
            }
        }
        display.active = true;
        display.backend = backendFromNative(info.backend_kind);
        captureResult.displays.push_back(std::move(display));
    }

    if (!valid && captureResult.errorMessage.isEmpty()) {
        captureResult.errorMessage = nativeCaptureError("Screenshot capture returned invalid data");
    }
    if (!valid) {
        captureResult.displays.clear();
    }
    captureResult.succeeded = valid;
    snow_capture_screenshot_result_destroy(nativeResult);
    SNOW_SHOT_CAPTURE_PERF_MILESTONE("capture.frames_wrapped");
    SNOW_SHOT_CAPTURE_PERF_MILESTONE("capture.result_posted");
    postCaptureResult(coordinator, std::move(captureResult));
}

bool ScreenshotCaptureWorker::ensureSession(const QVector<std::uint32_t>& excludedWindowIds) {
    const QString apiMode = snow_shot::storage::ScreenshotSettings().apiMode();
    const auto requested = snow_shot::presentation::capture::screenshotApiModeFromValue(
        apiMode.toLatin1().constData());
    const auto backend =
        snow_shot::presentation::capture::nativeBackendForNormalScreenshot(requested);
    if (m_session != nullptr && m_sessionBackend == backend &&
        m_sessionExcludedWindowIds == excludedWindowIds) {
        return true;
    }

    // Reuse the session while its requested policy and exclusions stay the same. Native Auto
    // can update its preferred backend as the display configuration changes.
    m_layoutRevision = 0;
    if (m_session != nullptr) {
        snow_capture_desktop_session_destroy(m_session);
        m_session = nullptr;
    }

    SnowCaptureDesktopSessionConfig config{};
    config.capture_retry_count = 1;
    config.capture_backend = backend;
    config.exclusions.windows = excludedWindowIds.constData();
    config.exclusions.window_count = static_cast<size_t>(excludedWindowIds.size());
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    // ScreenCaptureKit and the Windows desktop path both produce BGRA natively.
    config.pixel_format = SNOW_CAPTURE_PIXEL_FORMAT_BGRA8;
#endif
    m_session = snow_capture_desktop_session_create(&config);
    if (m_session == nullptr) {
        qWarning("Failed to create desktop capture session: %s", snow_capture_last_error_message());
        return false;
    }
    m_sessionBackend = backend;
    m_sessionExcludedWindowIds = excludedWindowIds;
    snow_shot::diagnostics::logEvent(
        QStringLiteral("snow_shot.capture"), QStringLiteral("capture.backend_ready"),
        {{QStringLiteral("backend"), static_cast<int>(backend)},
         {QStringLiteral("count"), static_cast<qint64>(config.capture_retry_count)}});
    return true;
}

bool ScreenshotCaptureWorker::sessionPrepared() const {
    if (m_session == nullptr) {
        return false;
    }

    SnowCaptureDesktopSessionState state{};
    if (snow_capture_desktop_session_state(m_session, &state) == 0) {
        return false;
    }
    return state.prepared != 0;
}

bool ScreenshotCaptureWorker::prepareSessionIfNeeded() {
    if (!ensureSession()) {
        return false;
    }
    if (sessionPrepared()) {
        return true;
    }
    if (snow_capture_desktop_session_prepare(m_session) != 0) {
        return true;
    }
    qWarning("Failed to prepare desktop capture session: %s",
             qPrintable(nativeCaptureError("Unknown preparation error")));
    snow_capture_desktop_session_destroy(std::exchange(m_session, nullptr));
    return false;
}

void ScreenshotCaptureWorker::postPrepared(
    quint64 requestId, const QPointer<ScreenshotCaptureCoordinator>& coordinator, bool ok) {
    if (coordinator.isNull()) {
        return;
    }

    QMetaObject::invokeMethod(coordinator,
                              snow_shot::runtime::trackRuntimeWork([coordinator, requestId, ok]() {
                                  if (!coordinator.isNull()) {
                                      emit coordinator->prepared(requestId, ok);
                                  }
                              }),
                              Qt::QueuedConnection);
}

void ScreenshotCaptureWorker::postCaptureResult(
    const QPointer<ScreenshotCaptureCoordinator>& coordinator, ScreenshotCaptureResult result) {
    QJsonObject fields{{QStringLiteral("operation"), QString::number(result.requestId)},
                       {QStringLiteral("count"), result.displays.size()},
                       {QStringLiteral("outcome"), result.succeeded ? QStringLiteral("succeeded")
                                                   : coordinator.isNull()
                                                       ? QStringLiteral("cancelled")
                                                       : QStringLiteral("failed")}};
    if (result.succeeded) {
        QStringList displayBackends;
        displayBackends.reserve(result.displays.size());
        for (const auto& display : result.displays) {
            displayBackends.append(QString::number(static_cast<int>(display.backend)));
        }
        // Structured diagnostics store scalar fields. Keep the backend codes in display order.
        fields.insert(QStringLiteral("display_backends"), displayBackends.join(u','));
        fields.insert(QStringLiteral("preferred_backend"), static_cast<int>(m_sessionBackend));
    }
    snow_shot::diagnostics::DiagnosticsService::instance().record(
        result.succeeded || coordinator.isNull() ? QtInfoMsg : QtWarningMsg,
        QStringLiteral("snow_shot.capture"), QStringLiteral("capture.finished"),
        result.errorMessage, fields);
    if (coordinator.isNull()) {
        return;
    }

    QMetaObject::invokeMethod(
        coordinator,
        snow_shot::runtime::trackRuntimeWork([coordinator, result = std::move(result)]() mutable {
            if (!coordinator.isNull()) {
                emit coordinator->captureFinished(std::move(result));
            }
        }),
        Qt::QueuedConnection);
}
