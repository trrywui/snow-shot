#include "snow_shot/app/edition.h"
#include "snow_shot/platform/macos/loginitemservice.h"
#include "snow_shot/storage/applicationstorage.h"
#include "snow_shot/storage/configurationschema.h"
#include "snow_shot/storage/configurationstore.h"
#include "snow_shot/storage/storageusagetracker.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <cstdio>
#include <cstdlib>

namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "%s\n", message);
        std::exit(1);
    }
}
} // namespace

int main(int argc, char** argv) {
    QCoreApplication application(argc, argv);
    namespace storage = snow_shot::storage;
    require(snow_shot::app::edition::isMacOS14Personal, "requires the personal edition");
    require(!storage::ConfigurationSchema::defaultValue(QStringLiteral("system/auto_start_at_boot"))
                 .toBool(),
            "fresh macOS settings preserve the upstream disabled login-item default");
    const auto disabled =
        storage::ConfigurationSchema::normalize(QStringLiteral("system/auto_start_at_boot"), false);
    require(disabled.valid && !disabled.value.toBool(), "users can disable launch at login");
    for (const auto& key : {QStringLiteral("pin_to_screen/automatic_text_recognition"),
                            QStringLiteral("screenshot/auto_recognize_qr_code"),
                            QStringLiteral("text_recognition/model_hot_start")}) {
        require(!storage::ConfigurationSchema::defaultValue(key).toBool(),
                "fresh personal settings must avoid automatic recognition");
        const auto enabled = storage::ConfigurationSchema::normalize(key, true);
        require(enabled.valid && enabled.value.toBool(),
                "users can still enable automatic recognition explicitly");
    }
    require(storage::ConfigurationSchema::defaultValue(
                QStringLiteral("text_recognition/resident_process"))
                .toBool(),
            "maintained builds preserve the upstream configurable OCR residency default");
    const auto nonResident = storage::ConfigurationSchema::normalize(
        QStringLiteral("text_recognition/resident_process"), false);
    require(nonResident.valid && !nonResident.value.toBool(),
            "users can disable OCR residency for lower idle memory");
    QTemporaryDir temporary;
    require(temporary.isValid(), "temporary personal data root exists");
    const QString configurationFile =
        QDir(temporary.path()).filePath(QStringLiteral("configuration.json"));
    {
        storage::ConfigurationStore configuration(configurationFile, true, true);
        require(
            configuration.setValue(QStringLiteral("text_recognition/resident_process"), false) &&
                configuration.flushNow().success,
            "disabling OCR residency must persist the user preference");
    }
    {
        storage::ConfigurationStore configuration(configurationFile, true, true);
        require(!configuration.value(QStringLiteral("text_recognition/resident_process")).toBool(),
                "the saved nonresident preference must override the upstream default");
    }
    const QString root = QDir(temporary.path()).filePath(QStringLiteral("user-data"));
    qputenv("SNOW_SHOT_PERSONAL_DATA_DIR", root.toUtf8());
    require(storage::StorageUsageTracker::defaultThumbnailCacheDirectory() ==
                QDir(root).filePath(QStringLiteral("cache/history-thumbnails")),
            "thumbnail cache stays inside personal data");
    require(storage::StorageUsageTracker::defaultRecordingTempDirectory() ==
                QDir(root).filePath(QStringLiteral("cache/recordings")),
            "recording temporary files stay inside personal data");
    storage::StorageInitializationOptions options;
    options.executableDirectory = temporary.path();
    options.appDataDirectory = root;
    const auto selection = storage::ApplicationStorage::resolveDirectory(options);
    require(selection.effectiveDirectory == root &&
                selection.mode == storage::StorageMode::ApplicationData,
            "startup resolves the removable personal data directory");
    const auto portable = temporary.filePath(QStringLiteral("portable"));
    QFile marker(temporary.filePath(snow_shot::app::edition::portableMarkerName()));
    const auto target = portable.toUtf8();
    require(marker.open(QIODevice::WriteOnly) && marker.write(target) == target.size(),
            "write a portable marker next to the test executable");
    marker.close();
    const auto isolated = storage::ApplicationStorage::resolveDirectory(options);
    require(isolated.effectiveDirectory == root && isolated.requestedDirectory == root &&
                isolated.mode == storage::StorageMode::ApplicationData &&
                !QFileInfo::exists(portable),
            "a portable marker must not redirect or probe the isolated development launch");
    qunsetenv("SNOW_SHOT_PERSONAL_DATA_DIR");
    const auto ordinary = storage::ApplicationStorage::resolveDirectory(options);
    require(ordinary.effectiveDirectory == portable &&
                ordinary.mode == storage::StorageMode::Portable,
            "ordinary launches still honor an explicit portable marker");
    std::puts("macOS 14 personal settings and storage tests passed");
}
