#include <aowis/map/terrain_data.h>
#include <aowis/map/terrain_provider.h>
#include <aowis/map/terrain_transfer.h>
#include <aowis/map/cascade_upstream_health.h>

#include "copernicus_terrain_provider.h"
#include "global_terrain_overview.h"

#include <QCoreApplication>
#include <QDir>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QMutexLocker>
#include <QEventLoop>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QElapsedTimer>
#include <QThread>
#include <QTimer>
#include <QUuid>
#include <QSaveFile>
#include <QStandardPaths>

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <memory>
#include <limits>
#include <numbers>

namespace Aowis::Map
{
namespace
{
constexpr double WebMercatorMaximumLatitudeDeg = 85.0511287798066;
constexpr int NormalizedTileLockTimeoutMs = 180000;
constexpr int NormalizedTileStaleLockMs = 10 * 60 * 1000;
constexpr qint64 MaximumCascadeTerrainTileBytes = MaximumCanonicalTerrainTileBytes;
constexpr int CascadeRequestTimeoutMs = 10000;

// One network manager per worker thread and transport (direct, or one per
// tunnel proxy), reused across terrain tiles so connections to an upstream
// are kept alive: a fresh manager per tile cost a new TCP (and TLS, and
// SOCKS5 CONNECT through the tunnel) handshake for every tile on links with
// a long round trip. QNetworkAccessManager is bound to its creating thread,
// hence thread_local; managers of a previous cascade generation (changed
// upstreams, restarted tunnels) are dropped on the next use. They are
// destroyed with the pool thread at the latest.
struct CascadeNetworkManagerDeleter
{
    void operator()(QNetworkAccessManager *manager) const
    {
        // A thread ending after the application object is gone (process
        // exit) leaves its manager to the operating system: Qt's network
        // internals must not be torn down without QCoreApplication.
        if (QCoreApplication::instance() != nullptr)
            delete manager;
    }
};
using CascadeNetworkManagerPointer =
    std::unique_ptr<QNetworkAccessManager, CascadeNetworkManagerDeleter>;

QNetworkAccessManager *cascadeNetworkManager(const MapCascadeUpstream &upstream,
                                             std::uint64_t generation)
{
    thread_local std::map<QString, CascadeNetworkManagerPointer> managers;
    thread_local std::uint64_t managers_generation = 0;
    if (managers_generation != generation)
    {
        managers.clear();
        managers_generation = generation;
    }
    const bool tunnelled = hasWireGuardTransport(upstream);
    const QString key = tunnelled ? cascadeProxyKey(upstream.proxy) : QStringLiteral("direct");
    CascadeNetworkManagerPointer &manager = managers[key];
    if (!manager)
    {
        manager.reset(new QNetworkAccessManager());
        // Tunnelled upstreams only through their tunnel; direct ones keep
        // Qt's default proxy behavior, exactly as before.
        if (tunnelled)
            manager->setProxy(upstream.proxy);
    }
    return manager.get();
}

struct TerrainGridPosition
{
    TerrainTileAddress address;
    double column = 0.0;
    double row = 0.0;
};

bool isValidWgs84Coordinate(double latitude_deg, double longitude_deg)
{
    return std::isfinite(latitude_deg) && std::isfinite(longitude_deg) &&
           latitude_deg >= -90.0 && latitude_deg <= 90.0 &&
           longitude_deg >= -180.0 && longitude_deg <= 180.0;
}

QString verticalDatumDiagnosticLabel(TerrainVerticalDatum datum)
{
    const QString identifier = terrainVerticalDatumId(datum);
    const QString authority_code = terrainVerticalDatumAuthorityCode(datum);
    if (authority_code.isEmpty())
        return identifier;
    return QStringLiteral("%1 (%2)").arg(identifier, authority_code);
}

std::optional<TerrainGridPosition> terrainGridPosition(double latitude_deg,
                                                       double longitude_deg,
                                                       int zoom)
{
    if (zoom < 0 || zoom > TerrainTileMaximumZoom)
        return std::nullopt;
    if (latitude_deg < -WebMercatorMaximumLatitudeDeg ||
        latitude_deg > WebMercatorMaximumLatitudeDeg)
    {
        return std::nullopt;
    }

    const quint64 tile_count = quint64(1) << zoom;
    const double tile_count_double = double(tile_count);
    double tile_x = (longitude_deg + 180.0) / 360.0 * tile_count_double;

    const double latitude_rad = latitude_deg * std::numbers::pi / 180.0;
    double tile_y = (1.0 - std::asinh(std::tan(latitude_rad)) / std::numbers::pi) *
                    0.5 * tile_count_double;

    tile_x = std::clamp(tile_x, 0.0, tile_count_double);
    tile_y = std::clamp(tile_y, 0.0, tile_count_double);

    quint64 tile_x_index = 0;
    double tile_x_fraction = 0.0;
    if (tile_x >= tile_count_double)
    {
        tile_x_index = tile_count - 1;
        tile_x_fraction = 1.0;
    }
    else
    {
        tile_x_index = quint64(std::floor(tile_x));
        tile_x_fraction = tile_x - double(tile_x_index);
    }

    quint64 tile_y_index = 0;
    double tile_y_fraction = 0.0;
    if (tile_y >= tile_count_double)
    {
        tile_y_index = tile_count - 1;
        tile_y_fraction = 1.0;
    }
    else
    {
        tile_y_index = quint64(std::floor(tile_y));
        tile_y_fraction = tile_y - double(tile_y_index);
    }

    TerrainGridPosition position;
    position.address.zoom = zoom;
    position.address.x = quint32(tile_x_index);
    position.address.y = quint32(tile_y_index);
    position.column = tile_x_fraction * double(TerrainTileCellCount);
    position.row = tile_y_fraction * double(TerrainTileCellCount);
    return position;
}

std::optional<double> bilinearElevation(const TerrainTile &tile,
                                        double column,
                                        double row)
{
    if (tile.elevations_m.size() != TerrainTileSampleCount ||
        !std::isfinite(column) || !std::isfinite(row) ||
        column < 0.0 || column > double(TerrainTileCellCount) ||
        row < 0.0 || row > double(TerrainTileCellCount))
    {
        return std::nullopt;
    }

    const int column0 = std::clamp(int(std::floor(column)), 0, TerrainTileCellCount);
    const int row0 = std::clamp(int(std::floor(row)), 0, TerrainTileCellCount);
    const int column1 = std::min(column0 + 1, TerrainTileCellCount);
    const int row1 = std::min(row0 + 1, TerrainTileCellCount);
    const double column_fraction = column - double(column0);
    const double row_fraction = row - double(row0);

    const int indices[4] = {
        row0 * TerrainTileGridSize + column0,
        row0 * TerrainTileGridSize + column1,
        row1 * TerrainTileGridSize + column0,
        row1 * TerrainTileGridSize + column1
    };
    const double weights[4] = {
        (1.0 - column_fraction) * (1.0 - row_fraction),
        column_fraction * (1.0 - row_fraction),
        (1.0 - column_fraction) * row_fraction,
        column_fraction * row_fraction
    };

    double weighted_elevation_m = 0.0;
    for (int index = 0; index < 4; ++index)
    {
        if (weights[index] <= std::numeric_limits<double>::epsilon())
            continue;

        const double elevation_m = double(tile.elevations_m.at(indices[index]));
        if (!std::isfinite(elevation_m))
            return std::nullopt;

        weighted_elevation_m += weights[index] * elevation_m;
    }

    if (!std::isfinite(weighted_elevation_m))
        return std::nullopt;
    return weighted_elevation_m;
}

qint64 positiveModulo(qint64 value, qint64 divisor)
{
    const qint64 remainder = value % divisor;
    return remainder < 0 ? remainder + divisor : remainder;
}

// MapTiles' column test: the range wraps around the antimeridian, a range
// at least as wide as the zoom level covers every column.
bool tileXInsideRange(qint64 tile_x, qint64 tile_count, qint64 tile_x_min, qint64 tile_x_max)
{
    const qint64 range_width = tile_x_max - tile_x_min + 1;
    if (range_width >= tile_count)
        return true;

    const qint64 first_wrapped_x = positiveModulo(tile_x_min, tile_count);
    const qint64 offset = positiveModulo(tile_x - first_wrapped_x, tile_count);
    return offset < range_width;
}

double tileYToLatitudeDeg(double tile_y, double tile_count)
{
    const double mercator_y = std::numbers::pi * (1.0 - 2.0 * tile_y / tile_count);
    return std::atan(std::sinh(mercator_y)) * 180.0 / std::numbers::pi;
}
}

QString terrainCacheDeletionStatusId(TerrainCacheDeletionStatus status)
{
    switch (status)
    {
        case TerrainCacheDeletionStatus::Deleted:
            return QStringLiteral("deleted");
        case TerrainCacheDeletionStatus::Disabled:
            return QStringLiteral("disabled");
        case TerrainCacheDeletionStatus::NotInitialized:
            return QStringLiteral("not-initialized");
        case TerrainCacheDeletionStatus::InvalidDataset:
            return QStringLiteral("invalid-dataset");
        case TerrainCacheDeletionStatus::InvalidRange:
            return QStringLiteral("invalid-range");
        case TerrainCacheDeletionStatus::Failed:
        default:
            return QStringLiteral("failed");
    }
}

QString terrainTileLookupStatusId(TerrainTileLookupStatus status)
{
    switch (status)
    {
        case TerrainTileLookupStatus::Ready:
            return QStringLiteral("ready");
        case TerrainTileLookupStatus::Disabled:
            return QStringLiteral("disabled");
        case TerrainTileLookupStatus::NotInitialized:
            return QStringLiteral("not-initialized");
        case TerrainTileLookupStatus::InvalidDataset:
            return QStringLiteral("invalid-dataset");
        case TerrainTileLookupStatus::InvalidAddress:
            return QStringLiteral("invalid-address");
        case TerrainTileLookupStatus::TileUnavailable:
            return QStringLiteral("tile-unavailable");
        case TerrainTileLookupStatus::TileReadError:
            return QStringLiteral("tile-read-error");
        case TerrainTileLookupStatus::CorruptTile:
            return QStringLiteral("corrupt-tile");
        case TerrainTileLookupStatus::RemoteFetchError:
            return QStringLiteral("remote-fetch-error");
        case TerrainTileLookupStatus::ProviderError:
            return QStringLiteral("provider-error");
        default:
            return QStringLiteral("tile-unavailable");
    }
}

QString terrainElevationLookupStatusId(TerrainElevationLookupStatus status)
{
    switch (status)
    {
        case TerrainElevationLookupStatus::Ready:
            return QStringLiteral("ready");
        case TerrainElevationLookupStatus::Disabled:
            return QStringLiteral("disabled");
        case TerrainElevationLookupStatus::NotInitialized:
            return QStringLiteral("not-initialized");
        case TerrainElevationLookupStatus::InvalidCoordinate:
            return QStringLiteral("invalid-coordinate");
        case TerrainElevationLookupStatus::InvalidDataset:
            return QStringLiteral("invalid-dataset");
        case TerrainElevationLookupStatus::InvalidVerticalDatum:
            return QStringLiteral("invalid-vertical-datum");
        case TerrainElevationLookupStatus::VerticalDatumConversionUnavailable:
            return QStringLiteral("vertical-datum-conversion-unavailable");
        case TerrainElevationLookupStatus::OutsideCoverage:
            return QStringLiteral("outside-coverage");
        case TerrainElevationLookupStatus::TileUnavailable:
            return QStringLiteral("tile-unavailable");
        case TerrainElevationLookupStatus::TileReadError:
            return QStringLiteral("tile-read-error");
        case TerrainElevationLookupStatus::CorruptTile:
            return QStringLiteral("corrupt-tile");
        case TerrainElevationLookupStatus::RemoteFetchError:
            return QStringLiteral("remote-fetch-error");
        case TerrainElevationLookupStatus::ProviderError:
            return QStringLiteral("provider-error");
        case TerrainElevationLookupStatus::NoData:
            return QStringLiteral("no-data");
        default:
            return QStringLiteral("tile-unavailable");
    }
}

TerrainData::TerrainData(const Config &config, QObject *parent)
    : QObject(parent),
      config(config),
      cascade_config(config.cascade)
{
    this->cascade_instance_id = QUuid::createUuid().toString(QUuid::WithoutBraces).toLatin1();
    this->cache_location = config.cache_location;
    if (!this->cache_location)
    {
        this->cache_location = std::make_shared<CacheLocation>(CacheLocationKind::Terrain);
        const QString directory = resolveCacheDirectory(config);
        if (!directory.isEmpty())
            this->cache_location->open(std::filesystem::path(
                QDir(directory).absolutePath().toStdU16String()));
    }
    if (config.copernicus_enabled)
        this->providers.push_back(std::make_unique<CopernicusTerrainProvider>(
            config.connect_timeout_seconds, config.inactivity_timeout_seconds,
            config.download_deadline_seconds, config.integration_source_url));
}

TerrainData::~TerrainData() = default;

TerrainData::Storage TerrainData::storage(const CacheFolderUse &folder) const
{
    Storage result;
    if (!folder) return result;
    result.folder = folder;
    result.paths.root = QString::fromStdU16String(folder->root.generic_u16string());
    const QDir root(result.paths.root);
    result.paths.normalized = root.filePath(QStringLiteral("normalized"));
    result.paths.providers = root.filePath(QStringLiteral("providers"));
    result.paths.offline_packages = this->config.permanent_data_directory.isEmpty()
        ? root.filePath(QStringLiteral("offline-packages"))
        : QDir(this->config.permanent_data_directory).filePath(QStringLiteral("terrain"));
    return result;
}

QString TerrainData::storageProblem() const
{
    const std::string reason = this->cache_location->closedReason();
    return reason.empty() ? QStringLiteral("The folder for terrain is not available")
                          : QString::fromStdString(reason);
}

TerrainCacheStorageStatistics TerrainData::cacheStorageStatistics() const
{
    const CacheFolderUse folder = this->cache_location->read();
    if (!folder) return {
        scanCacheStorage({}, CacheStorageKind::NormalizedTerrain),
        scanCacheStorage({}, CacheStorageKind::TerrainSources)};
    return {
        scanCacheStorage(folder->tiles, CacheStorageKind::NormalizedTerrain),
        scanCacheStorage(folder->root / "providers", CacheStorageKind::TerrainSources)};
}

bool TerrainData::flushCacheAccessIndex()
{
    const CacheFolderUse folder = this->cache_location->read();
    return !folder || folder->index.flush();
}

std::string TerrainData::cacheStorageKey(const Storage &storage, const QString &path)
{
    const QDir root(QDir(storage.paths.normalized).absolutePath());
    const QString key = root.relativeFilePath(QFileInfo(path).absoluteFilePath());
    return key.toUtf8().toStdString();
}

bool TerrainData::setCacheStoragePolicy(const CacheStoragePolicy &policy)
{
    const Storage storage = this->storage(this->cache_location->read());
    if (!storage) return policy.maximum_bytes == 0;
    if (policy.maximum_bytes && cacheStorageRootsOverlap(storage.folder->tiles,
        std::filesystem::path(QDir(storage.paths.offline_packages).absolutePath().toStdU16String())))
        return false;
    return this->cache_location->setStoragePolicy(policy);
}

CacheCleanupResult TerrainData::lastCacheCleanup() const
{
    const CacheFolderUse folder = this->cache_location->read();
    return folder ? folder->index.lastCleanup() : CacheCleanupResult();
}

std::string TerrainData::cacheProtectionNamespace(const QString &dataset) const
{
    const QString path = normalizedTerrainTileRelativePath(dataset, {0, 0, 0});
    return path.isEmpty() ? std::string() : path.section(QLatin1Char('/'), 0, 2).toUtf8().toStdString();
}

bool TerrainData::replaceCacheProtectionGroup(const CacheProtectionGroup &group)
{
    const CacheFolderUse folder = this->cache_location->write();
    return folder && folder->index.replaceProtectionGroup(CacheStorageKind::NormalizedTerrain, group);
}

bool TerrainData::removeCacheProtectionGroup(const std::string &id)
{
    const CacheFolderUse folder = this->cache_location->write();
    return folder && folder->index.removeProtectionGroup(id);
}

std::optional<std::vector<CacheProtectionGroup>> TerrainData::cacheProtectionGroups() const
{
    const CacheFolderUse folder = this->cache_location->read();
    return folder ? folder->index.protectionGroups(CacheStorageKind::NormalizedTerrain) : std::nullopt;
}

void TerrainData::setCascadeInstanceId(const QByteArray &instance_id)
{
    this->cascade_instance_id = instance_id;
}

void TerrainData::setCascadeConfig(const MapCascadeConfig &cascade)
{
    bool upstreams_changed = false;
    {
        QMutexLocker lock(&this->cascade_config_mutex);
        upstreams_changed = this->cascade_config.upstreams != cascade.upstreams ||
            this->cascade_config.allow_direct_fetch != cascade.allow_direct_fetch;
        this->cascade_config = cascade;
    }
    if (!upstreams_changed)
        return;
    // Downloads in flight follow the previous source policy: cancel them
    // (callers retry with the new order) and forget cooldowns and learned
    // instances of upstreams that may have been replaced or re-credentialed.
    this->cascade_cancel_generation.fetch_add(1, std::memory_order_acq_rel);
    this->upstream_health.reset();
}

QHash<QString, CascadeUpstreamState> TerrainData::upstreamHealth() const
{
    return this->upstream_health.snapshot();
}

QStringList TerrainData::cascadeCandidates(const QByteArray &cascade_trace) const
{
    const MapCascadeConfig cascade = cascadeConfig();
    const QList<QByteArray> trace_ids = cascadeTraceIds(cascade_trace);
    QStringList names;
    for (const MapCascadeUpstream &upstream : cascade.upstreams)
        if (cascadeUpstreamUsable(upstream) &&
            !this->upstream_health.instanceInTrace(upstream.name, trace_ids))
            names.append(upstream.name);
    return names;
}

bool TerrainData::cascadeJoinConflicts(const QStringList &upstream_names,
                                       const QByteArray &incoming_trace) const
{
    const QList<QByteArray> trace_ids = cascadeTraceIds(incoming_trace);
    for (const QString &name : upstream_names)
        if (this->upstream_health.refusesJoin(name, trace_ids, this->cascade_instance_id))
            return true;
    return false;
}

MapCascadeConfig TerrainData::cascadeConfig() const
{
    QMutexLocker lock(&this->cascade_config_mutex);
    return this->cascade_config;
}

bool TerrainData::initialize(QString *error_message)
{
    if (error_message != nullptr)
        error_message->clear();

    if (!this->config.enabled)
    {
        this->initialized = true;
        return true;
    }

    // The application knows whether its folder is there, and says so.
    if (this->config.cache_location)
    {
        this->initialized = true;
        return true;
    }

    const StoragePaths paths = storagePaths();
    if (paths.root.trimmed().isEmpty())
    {
        if (error_message != nullptr)
            *error_message = QStringLiteral("Terrain cache directory resolved to an empty path");
        return false;
    }

    if (!ensureStorageDirectory(paths.root, QStringLiteral("terrain cache"), error_message))
        return false;
    if (!ensureStorageDirectory(paths.normalized,
                                QStringLiteral("normalized terrain store"), error_message))
    {
        return false;
    }
    if (!ensureStorageDirectory(paths.providers,
                                QStringLiteral("terrain provider cache"), error_message))
    {
        return false;
    }
    if (!ensureStorageDirectory(paths.offline_packages,
                                QStringLiteral("offline terrain package store"), error_message))
    {
        return false;
    }

    this->initialized = true;
    return true;
}

bool TerrainData::isEnabled() const
{
    return this->config.enabled;
}

bool TerrainData::isInitialized() const
{
    return this->initialized;
}

bool TerrainData::isRemoteFetchEnabled() const
{
    return this->config.enabled && this->config.remote_fetch_enabled;
}

TerrainData::StoragePaths TerrainData::storagePaths() const
{
    return storage(this->cache_location->read()).paths;
}

QString TerrainData::normalizedTilePath(const QString &dataset,
                                        const TerrainTileAddress &address) const
{
    return normalizedTilePath(storage(this->cache_location->read()), dataset, address);
}

QString TerrainData::normalizedTilePath(const Storage &storage, const QString &dataset,
                                        const TerrainTileAddress &address)
{
    const QString relative_path = normalizedTerrainTileRelativePath(dataset, address);
    if (!storage || relative_path.isEmpty())
        return QString();

    return QDir(storage.paths.normalized).filePath(relative_path);
}

QVector<TerrainDatasetInfo> TerrainData::datasets() const
{
    QVector<TerrainDatasetInfo> result;
    for (const std::unique_ptr<TerrainProvider> &provider : this->providers)
        result.append(provider->datasets());
    // Advertise coarse levels only when the complete local overview exists.
    // Cascading peers may install the same pack without contacting a provider.
    if (GlobalTerrainOverview::available(storagePaths().offline_packages))
        for (TerrainDatasetInfo &info : result)
            if (info.dataset == GlobalTerrainOverview::Dataset)
            {
                info.native_minimum_zoom = info.minimum_zoom;
                info.minimum_zoom = 0;
            }
    return result;
}

TerrainUpstreamActivity TerrainData::upstreamActivity() const
{
    TerrainUpstreamActivity total;
    total.active = this->cascade_active.load(std::memory_order_relaxed);
    for (const std::unique_ptr<TerrainProvider> &provider : this->providers)
    {
        const TerrainUpstreamActivity activity = provider->upstreamActivity();
        total.active += activity.active;
        total.queued += activity.queued;
    }
    return total;
}

void TerrainData::cancelUpstreamDownloads()
{
    this->cascade_cancel_generation.fetch_add(1, std::memory_order_acq_rel);
    for (const std::unique_ptr<TerrainProvider> &provider : this->providers)
        provider->cancelUpstreamDownloads();
}

std::optional<TerrainCacheDeletionResult> TerrainData::rejectCacheDeletion(
    const QString &dataset, int zoom, int tile_x_min, int tile_x_max,
    int tile_y_min, int tile_y_max) const
{
    TerrainCacheDeletionResult result;
    if (!this->config.enabled)
    {
        result.status = TerrainCacheDeletionStatus::Disabled;
        result.error_message = QStringLiteral("Terrain subsystem is disabled");
        return result;
    }
    if (!this->initialized)
    {
        result.status = TerrainCacheDeletionStatus::NotInitialized;
        result.error_message = QStringLiteral("Terrain subsystem is not initialized");
        return result;
    }
    if (!isValidTerrainDatasetId(dataset))
    {
        result.status = TerrainCacheDeletionStatus::InvalidDataset;
        result.error_message = QStringLiteral("Invalid terrain dataset identifier");
        return result;
    }
    if (zoom < 0 || zoom > TerrainTileMaximumZoom ||
        tile_x_min > tile_x_max || tile_y_min > tile_y_max)
    {
        result.status = TerrainCacheDeletionStatus::InvalidRange;
        result.error_message = QStringLiteral("Invalid terrain cache deletion range");
        return result;
    }
    return std::nullopt;
}

TerrainCacheDeletionResult TerrainData::deleteNormalizedTiles(
    const QString &dataset, int zoom, int tile_x_min, int tile_x_max,
    int tile_y_min, int tile_y_max) const
{
    const std::optional<TerrainCacheDeletionResult> rejected =
        rejectCacheDeletion(dataset, zoom, tile_x_min, tile_x_max, tile_y_min, tile_y_max);
    if (rejected.has_value())
        return rejected.value();

    TerrainCacheDeletionResult result;
    const Storage storage = this->storage(this->cache_location->write());
    if (!storage)
    {
        result.status = TerrainCacheDeletionStatus::Failed;
        result.error_message = storageProblem();
        return result;
    }
    const qint64 tile_count = qint64(1) << zoom;
    const qint64 bounded_y_min = std::max<qint64>(0, tile_y_min);
    const qint64 bounded_y_max = std::min<qint64>(tile_count - 1, tile_y_max);
    if (bounded_y_min > bounded_y_max)
        return result;

    // The zoom directory from the canonical tile path (the layout is defined
    // once, normalizedTerrainTileRelativePath()): <zoom>/<x>/<y>.aowterrain.
    TerrainTileAddress origin_address;
    origin_address.zoom = zoom;
    const QString origin_path = normalizedTilePath(storage, dataset, origin_address);
    if (origin_path.isEmpty())
    {
        result.status = TerrainCacheDeletionStatus::InvalidRange;
        result.error_message = QStringLiteral("Invalid terrain cache deletion range");
        return result;
    }
    const QString zoom_path = QFileInfo(QFileInfo(origin_path).absolutePath()).absolutePath();
    QDir zoom_directory(zoom_path);
    if (!zoom_directory.exists())
        return result;

    const QString tile_suffix = QStringLiteral(".") + terrainTileFileExtension();
    const QStringList x_directory_names =
        zoom_directory.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &x_directory_name : x_directory_names)
    {
        bool tile_x_valid = false;
        const qint64 tile_x = x_directory_name.toLongLong(&tile_x_valid);
        if (!tile_x_valid || tile_x < 0 || tile_x >= tile_count ||
            !tileXInsideRange(tile_x, tile_count, tile_x_min, tile_x_max))
        {
            continue;
        }

        QDir x_directory(zoom_directory.filePath(x_directory_name));
        const QStringList tile_file_names = x_directory.entryList(
            QStringList() << (QStringLiteral("*") + tile_suffix), QDir::Files);
        for (const QString &tile_file_name : tile_file_names)
        {
            bool tile_y_valid = false;
            const qint64 tile_y =
                tile_file_name.left(tile_file_name.size() - tile_suffix.size()).toLongLong(&tile_y_valid);
            if (!tile_y_valid || tile_y < bounded_y_min || tile_y > bounded_y_max)
                continue;

            // A fill of this tile (terrainTile(), per-tile lock) only runs
            // while the file is missing or corrupt and replaces it atomically
            // (QSaveFile): removing it underneath is safe either way.
            const QString tile_path = x_directory.filePath(tile_file_name);
            const CacheAccessIndex::PayloadLease lease = storage.folder->index.leasePayload(
            cacheStorageKey(storage, tile_path));
            if (QFile::remove(tile_path))
            {
                ++result.deleted_count;
                continue;
            }

            result.status = TerrainCacheDeletionStatus::Failed;
            if (result.error_message.isEmpty())
            {
                result.error_message =
                    QStringLiteral("Failed to delete normalized terrain tile: %1").arg(tile_path);
            }
        }

        // Only succeeds when nothing is left (lock files of running fills).
        zoom_directory.rmdir(x_directory_name);
    }

    QDir(QFileInfo(zoom_path).absolutePath()).rmdir(QString::number(zoom));
    return result;
}

TerrainCacheDeletionResult TerrainData::deleteSourceData(
    const QString &dataset, int zoom, int tile_x_min, int tile_x_max,
    int tile_y_min, int tile_y_max)
{
    const std::optional<TerrainCacheDeletionResult> rejected =
        rejectCacheDeletion(dataset, zoom, tile_x_min, tile_x_max, tile_y_min, tile_y_max);
    if (rejected.has_value())
        return rejected.value();

    TerrainCacheDeletionResult result;
    const Storage storage = this->storage(this->cache_location->write());
    if (!storage)
    {
        result.status = TerrainCacheDeletionStatus::Failed;
        result.error_message = storageProblem();
        return result;
    }
    const qint64 tile_count = qint64(1) << zoom;
    const qint64 bounded_y_min = std::max<qint64>(0, tile_y_min);
    const qint64 bounded_y_max = std::min<qint64>(tile_count - 1, tile_y_max);
    if (bounded_y_min > bounded_y_max)
        return result;

    // The range's geographic box: unwrapped longitudes (the x range may
    // start west of column 0 or end east of the last one), latitudes from
    // the clamped rows' outer edges.
    const double tile_count_double = double(tile_count);
    TerrainGeographicBox box;
    if (qint64(tile_x_max) - tile_x_min + 1 >= tile_count)
    {
        box.west_deg = -180.0;
        box.east_deg = 180.0;
    }
    else
    {
        box.west_deg = double(tile_x_min) / tile_count_double * 360.0 - 180.0;
        box.east_deg = double(qint64(tile_x_max) + 1) / tile_count_double * 360.0 - 180.0;
    }
    box.north_deg = tileYToLatitudeDeg(double(bounded_y_min), tile_count_double);
    box.south_deg = tileYToLatitudeDeg(double(bounded_y_max + 1), tile_count_double);

    bool dataset_supported = false;
    for (const std::unique_ptr<TerrainProvider> &provider : this->providers)
    {
        if (!provider->supportsDataset(dataset))
            continue;

        dataset_supported = true;
        const TerrainSourceDeletionResult provider_result =
            provider->deleteSourceData(dataset, box, storage.paths.providers);
        result.deleted_count += provider_result.deleted_count;
        if (!provider_result.ok)
        {
            result.status = TerrainCacheDeletionStatus::Failed;
            if (result.error_message.isEmpty())
                result.error_message = provider_result.error_message;
        }
    }

    if (!dataset_supported)
    {
        result.status = TerrainCacheDeletionStatus::InvalidDataset;
        result.error_message = QStringLiteral(
            "No terrain provider supports dataset '%1'").arg(dataset);
    }
    return result;
}

TerrainAnalysisGridResult TerrainData::analysisGrid(
    const TerrainAnalysisGridRequest &request, bool allow_remote_fetch) const
{
    const MapCascadeConfig cascade = cascadeConfig();
    TerrainAnalysisGridResult result;
    if (!this->config.enabled || !this->initialized)
    {
        result.status = TerrainProviderFetchStatus::SourceUnavailable;
        result.error_message = QStringLiteral("Terrain subsystem disabled or not initialized");
        return result;
    }
    if (!isValidTerrainDatasetId(request.dataset))
    {
        result.status = TerrainProviderFetchStatus::UnsupportedDataset;
        result.error_message = QStringLiteral("Invalid terrain dataset identifier");
        return result;
    }
    const bool may_download = this->config.remote_fetch_enabled && allow_remote_fetch &&
        cascade.allow_direct_fetch;
    const Storage storage = this->storage(may_download ? this->cache_location->write()
                                                       : this->cache_location->read());
    if (!storage)
    {
        result.status = TerrainProviderFetchStatus::SourceReadError;
        result.error_message = storageProblem();
        return result;
    }
    for (const std::unique_ptr<TerrainProvider> &provider : this->providers)
    {
        if (provider->supportsDataset(request.dataset))
            return provider->fetchAnalysisGrid(request, storage.paths.providers, may_download);
    }
    result.status = TerrainProviderFetchStatus::UnsupportedDataset;
    result.error_message = QStringLiteral("Unrecognized terrain dataset");
    return result;
}

bool TerrainData::permitsGridAcquisition(const TerrainAnalysisGridRequest &request) const
{
    if (this->config.coverage_profile.isEmpty())
        return true;
    int zoom = TerrainTileMaximumZoom;
    for (const std::unique_ptr<TerrainProvider> &provider : this->providers)
    {
        if (!provider->supportsDataset(request.dataset))
            continue;
        const QVector<TerrainDatasetInfo> infos = provider->datasets();
        for (const TerrainDatasetInfo &info : infos)
        {
            if (info.dataset == request.dataset)
                zoom = info.maximum_zoom;
        }
        break;
    }
    DownloadCoverage::Bounds area;
    area.west = request.bounds.west_deg;
    area.south = request.bounds.south_deg;
    area.east = request.bounds.east_deg;
    area.north = request.bounds.north_deg;
    return this->config.download_coverage.permitsArea(this->config.coverage_profile, zoom, area);
}

TerrainProviderFetchResult TerrainData::acquireGridSources(
    const TerrainAnalysisGridRequest &request,
    const std::shared_ptr<std::atomic_bool> &cancel_requested) const
{
    const MapCascadeConfig cascade = cascadeConfig();
    TerrainProviderFetchResult result;
    result.status = TerrainProviderFetchStatus::Ready;
    // Outside coverage, the CPU stage still serves already cached sources.
    if (!this->initialized || !this->config.remote_fetch_enabled ||
        !permitsGridAcquisition(request))
        return result;
    const Storage storage = this->storage(this->cache_location->write());
    if (!storage || !storage.folder->present())
    {
        result.status = TerrainProviderFetchStatus::SourceReadError;
        result.error_message = storageProblem();
        return result;
    }
    for (const std::unique_ptr<TerrainProvider> &provider : this->providers)
    {
        if (provider->supportsDataset(request.dataset))
            return provider->acquireGridSources(request, storage.paths.providers,
                                                cascade.allow_direct_fetch,
                                                cancel_requested);
    }
    return result;
}

// Executed on the remote-acquisition worker (or an embedded MAP caller),
// never on the HTTP event-loop thread. Fetch exactly one canonical normalized
// tile and publish only after complete format, CRC, identity and revision checks.
//
// Requests ask for cache-first delivery: an upstream that does not have the
// tile yet starts acquiring it (possibly a long Copernicus download, or its
// own upstreams) and answers 202 at once; this worker polls it until the tile
// is ready, the download deadline passes, or the job is canceled. The
// upstream keeps working while nobody is connected, so a slow acquisition at
// the hub is no longer cut off by this side's request timeout. An upstream
// release without cache-first support simply answers when it has the tile,
// as before; the per-request timeout below is an inactivity limit for both.
TerrainProviderFetchResult TerrainData::fetchNormalizedFromUpstreams(
    const Storage &storage, const QString &dataset, const TerrainTileAddress &address,
    const std::shared_ptr<std::atomic_bool> &cancel_requested,
    const QByteArray &cascade_trace, bool *upstream_busy,
    TerrainCascadePoll *poll) const
{
    if (upstream_busy != nullptr) *upstream_busy = false;
    const bool resuming = poll != nullptr && poll->active;
    if (poll != nullptr) poll->pending = false;
    const MapCascadeConfig cascade = cascadeConfig();
    TerrainProviderFetchResult result;
    result.status = TerrainProviderFetchStatus::SourceUnavailable;
    if (cascade.upstreams.isEmpty())
        return result;

    // A resumed poll keeps the generation of its first call: a cancellation
    // or upstream change while it waited between polls must still apply.
    const std::uint64_t generation = resuming ? poll->generation :
        this->cascade_cancel_generation.load(std::memory_order_acquire);
    if (poll != nullptr && !resuming)
    {
        poll->active = true;
        poll->generation = generation;
        poll->upstream_index = 0;
    }
    const QByteArray visited = cascade_trace.isEmpty()
        ? this->cascade_instance_id : cascade_trace + ',' + this->cascade_instance_id;
    // An upstream whose instance already handled this request is waiting
    // for us: asking it could only end in its loop refusal or a timeout.
    const QList<QByteArray> trace_ids = cascadeTraceIds(cascade_trace);
    const QString relative_path = QStringLiteral("/terrain/v2/%1/%2/%3/%4.aowterrain")
        .arg(dataset).arg(address.zoom).arg(address.x).arg(address.y);
    const std::function<bool()> canceled = [this, generation, &cancel_requested]() -> bool
    {
        return generation != this->cascade_cancel_generation.load(std::memory_order_acquire) ||
               (cancel_requested && cancel_requested->load(std::memory_order_acquire));
    };
    const qint64 poll_budget_ms = qint64(qMax(1, this->config.download_deadline_seconds)) * 1000;
    if (canceled())
    {
        result.status = TerrainProviderFetchStatus::Cancelled;
        result.error_message = QStringLiteral("Terrain cascade canceled");
        return result;
    }

    const qsizetype first_index = resuming ? poll->upstream_index : 0;
    for (qsizetype upstream_index = first_index; upstream_index < cascade.upstreams.size();
         ++upstream_index)
    {
        const MapCascadeUpstream &upstream = cascade.upstreams.at(upstream_index);
        const bool resumed_upstream = resuming && upstream_index == first_index;
        // A WireGuard upstream only through its running tunnel, never directly.
        if (!cascadeUpstreamUsable(upstream)) continue;
        if (this->upstream_health.coolingDown(upstream.name, QDateTime::currentMSecsSinceEpoch()) ||
            this->upstream_health.instanceInTrace(upstream.name, trace_ids))
            continue;
        if (canceled())
        {
            result.status = TerrainProviderFetchStatus::Cancelled;
            result.error_message = QStringLiteral("Terrain cascade canceled");
            return result;
        }

        QUrl url = upstream.url;
        url.setPath(url.path().chopped(url.path().endsWith('/') ? 1 : 0) + relative_path);
        QNetworkRequest request(url);
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                             QNetworkRequest::ManualRedirectPolicy);
        // Inactivity limit: no bytes for this long ends the attempt. A 202
        // arrives at once, so an upstream that is still working never hits it.
        request.setTransferTimeout(CascadeRequestTimeoutMs);
        request.setRawHeader("Accept", terrainTileMimeType().toUtf8());
        // Always explicit: without the header Qt advertises its own encodings
        // (zstd included in current Qt releases), the upstream then sends
        // zstd although this side did not ask for it, and the response is
        // rejected below as an incompatible representation.
        request.setRawHeader("Accept-Encoding",
                             cascade.poor_internet_mode ? "zstd" : "identity");
        request.setRawHeader("X-AOWIS-Cascade-Visited", visited);
        request.setRawHeader(CascadeTileDeliveryHeader, CascadeTileDeliveryCacheFirst);
        if (!upstream.api_key.isEmpty())
            request.setRawHeader("X-API-Key", upstream.api_key);

        QNetworkAccessManager *network = cascadeNetworkManager(upstream, generation);
        QElapsedTimer polling;
        if (resumed_upstream && poll->polling.isValid())
            polling = poll->polling;
        else
            polling.start();
        bool next_upstream = false;
        while (!next_upstream)
        {
            this->cascade_active.fetch_add(1, std::memory_order_relaxed);
            QNetworkReply *reply = network->get(request);
            QEventLoop loop;
            QObject::connect(reply, &QNetworkReply::downloadProgress, reply,
                             [reply](qint64 received, qint64 total)
            {
                if (received > maximumCompressedTerrainTileBytes() ||
                    total > maximumCompressedTerrainTileBytes())
                    reply->abort();
            });
            QTimer cancel_poll;
            cancel_poll.setInterval(50);
            QObject::connect(&cancel_poll, &QTimer::timeout, reply, [reply, &canceled]()
            {
                if (canceled() && !reply->isFinished())
                    reply->abort();
            });
            cancel_poll.start();
            QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
            if (!reply->isFinished()) loop.exec();
            cancel_poll.stop();
            this->cascade_active.fetch_sub(1, std::memory_order_relaxed);

            const QVariant status_attribute = reply->attribute(
                QNetworkRequest::HttpStatusCodeAttribute);
            const int http_status = status_attribute.toInt();
            const QByteArray instance = reply->rawHeader(CascadeInstanceHeader).trimmed();
            const bool answered = isCascadeInstanceId(instance);
            const bool busy = reply->rawHeader(CascadeUpstreamStatusHeader).trimmed() ==
                QByteArray(CascadeUpstreamStatusBusy);
            const int retry_after_s = reply->rawHeader("Retry-After").trimmed().toInt();
            // Qt reports HTTP 4xx/5xx as network errors too; only a reply
            // without any HTTP status is a transport failure.
            const bool transport_failed = !status_attribute.isValid();
            const QString transport_error = reply->errorString();
            const QByteArray revision = reply->rawHeader("X-AOWIS-Terrain-Revision").trimmed();
            const QString content_type = reply->header(QNetworkRequest::ContentTypeHeader)
                .toString().section(';', 0, 0).trimmed().toLower();
            const QByteArray content_encoding = reply->rawHeader("Content-Encoding").trimmed();
            const bool succeeded = reply->error() == QNetworkReply::NoError && http_status == 200;
            const QByteArray wire_bytes = succeeded ? reply->readAll() : QByteArray();
            const QByteArray content_length_header = reply->rawHeader("Content-Length").trimmed();
            bool declared_length_valid = false;
            const qint64 declared_length = content_length_header.toLongLong(&declared_length_valid);
            // Deleted here, not with deleteLater(): the network manager is
            // reused by later requests of this thread, and this worker runs
            // no event loop that would ever process the deferred deletion.
            delete reply;

            if (canceled())
            {
                result.status = TerrainProviderFetchStatus::Cancelled;
                result.error_message = QStringLiteral("Terrain cascade canceled");
                return result;
            }
            const qint64 now_ms = QDateTime::currentMSecsSinceEpoch();
            if (transport_failed || (!answered && http_status >= 500))
            {
                // Did not reach a MAP server: an outage of this upstream.
                result.status = TerrainProviderFetchStatus::NetworkError;
                result.error_message = transport_failed
                    ? QStringLiteral("MAP upstream '%1' is unreachable: %2")
                          .arg(upstream.name, transport_error)
                    : QStringLiteral("MAP upstream '%1' returned HTTP %2 without MAP identity")
                          .arg(upstream.name).arg(http_status);
                this->upstream_health.recordUnreachable(upstream.name, result.error_message, now_ms);
                next_upstream = true;
                continue;
            }
            this->upstream_health.recordAnswered(upstream.name, instance, now_ms);
            if (http_status == 202)
            {
                if (polling.elapsed() >= poll_budget_ms)
                {
                    result.status = TerrainProviderFetchStatus::NetworkError;
                    result.error_message = QStringLiteral(
                        "MAP upstream '%1' did not deliver the terrain tile within %2 s")
                        .arg(upstream.name).arg(poll_budget_ms / 1000);
                    next_upstream = true;
                    continue;
                }
                // Retry-After clamped to 1..5 s: soon enough to pick up a
                // finished tile quickly, far enough apart to stay cheap.
                const qint64 wait_ms = qint64(qBound(1, retry_after_s, 5)) * 1000;
                if (poll != nullptr)
                {
                    // Hand the wait back to the caller: no worker sleeps.
                    poll->pending = true;
                    poll->retry_after_ms = int(wait_ms);
                    poll->upstream_index = upstream_index;
                    poll->polling = polling;
                    result.status = TerrainProviderFetchStatus::SourceUnavailable;
                    result.error_message = QStringLiteral(
                        "MAP upstream '%1' is still acquiring the terrain tile").arg(upstream.name);
                    return result;
                }
                QElapsedTimer waited;
                waited.start();
                while (waited.elapsed() < wait_ms)
                {
                    if (canceled())
                    {
                        result.status = TerrainProviderFetchStatus::Cancelled;
                        result.error_message = QStringLiteral("Terrain cascade canceled");
                        return result;
                    }
                    QThread::msleep(50);
                }
                continue; // Poll the same upstream again.
            }
            if (!succeeded)
            {
                result.status = TerrainProviderFetchStatus::NetworkError;
                result.error_message = busy
                    ? QStringLiteral("MAP upstream '%1' is busy").arg(upstream.name)
                    : QStringLiteral("MAP upstream '%1' returned HTTP %2")
                          .arg(upstream.name).arg(http_status);
                if (busy && upstream_busy != nullptr) *upstream_busy = true;
                next_upstream = true;
                continue;
            }
            if (content_type != terrainTileMimeType() ||
                revision != QByteArray::number(TerrainNormalizationRevision) ||
                (content_encoding != "zstd" && !content_encoding.isEmpty()) ||
                (content_encoding == "zstd" && !cascade.poor_internet_mode) ||
                wire_bytes.isEmpty() || wire_bytes.size() > maximumCompressedTerrainTileBytes() ||
                (declared_length_valid && declared_length != wire_bytes.size()))
            {
                result.status = TerrainProviderFetchStatus::NetworkError;
                result.error_message = QStringLiteral("MAP upstream '%1' returned an incompatible terrain representation")
                    .arg(upstream.name);
                next_upstream = true;
                continue;
            }
            QByteArray bytes;
            if (content_encoding == "zstd")
            {
                QString decompression_error;
                const std::optional<QByteArray> restored = decompressTerrainTileFromTransfer(
                    wire_bytes, &decompression_error);
                if (!restored.has_value())
                {
                    result.status = TerrainProviderFetchStatus::NetworkError;
                    result.error_message = QStringLiteral("MAP upstream '%1': %2")
                        .arg(upstream.name, decompression_error);
                    next_upstream = true;
                    continue;
                }
                bytes = restored.value();
            }
            else
                bytes = wire_bytes;
            if (bytes.size() > MaximumCascadeTerrainTileBytes)
            {
                result.status = TerrainProviderFetchStatus::NetworkError;
                result.error_message = QStringLiteral("MAP upstream returned oversized canonical terrain");
                next_upstream = true;
                continue;
            }
            QString decode_error;
            const std::optional<TerrainTile> tile = decodeTerrainTile(bytes, &decode_error);
            if (!tile.has_value() || tile->dataset != dataset ||
                tile->address.zoom != address.zoom || tile->address.x != address.x ||
                tile->address.y != address.y)
            {
                result.status = TerrainProviderFetchStatus::NetworkError;
                result.error_message = QStringLiteral("MAP upstream '%1' returned invalid terrain data: %2")
                    .arg(upstream.name, decode_error);
                next_upstream = true;
                continue;
            }

            if (canceled())
            {
                result.status = TerrainProviderFetchStatus::Cancelled;
                result.error_message = QStringLiteral("Terrain cascade canceled");
                return result;
            }
            const QString file_path = normalizedTilePath(storage, dataset, address);
            QString directory_error;
            if (!ensureNormalizedTileDirectory(storage, QFileInfo(file_path).absolutePath(),
                                               &directory_error))
            {
                result.status = TerrainProviderFetchStatus::SourceReadError;
                result.error_message = directory_error;
                return result;
            }
            const CacheDiskWriteReservation reservation = reserveCacheDiskWrite(
                std::filesystem::path(QFileInfo(file_path).absolutePath().toStdU16String()),
                std::uint64_t(bytes.size()));
            if (!reservation)
            {
                result.status = TerrainProviderFetchStatus::SourceReadError;
                result.error_message = QStringLiteral("Insufficient or unavailable cache disk space for normalized terrain");
                return result;
            }
            QSaveFile file(file_path);
            if (!file.open(QIODevice::WriteOnly))
            {
                result.status = TerrainProviderFetchStatus::SourceReadError;
                result.error_message = file.errorString();
                return result;
            }
            if (file.write(bytes) != bytes.size() || !file.commit())
            {
                result.status = TerrainProviderFetchStatus::SourceReadError;
                result.error_message = file.errorString();
                file.cancelWriting();
                return result;
            }
            storage.folder->index.recordPublished(cacheStorageKey(storage, file_path), std::uint64_t(bytes.size()));
            result.status = TerrainProviderFetchStatus::Ready;
            result.origin = TerrainDataOrigin::Cache;
            result.error_message.clear();
            return result;
        }
    }
    return result;
}

TerrainProviderFetchResult TerrainData::acquireTileSources(
    const QString &dataset, const TerrainTileAddress &address,
    const std::shared_ptr<std::atomic_bool> &cancel_requested,
    const QByteArray &cascade_trace, TerrainCascadePoll *poll) const
{
    if (poll != nullptr) poll->pending = false;
    const MapCascadeConfig cascade = cascadeConfig();
    TerrainProviderFetchResult result;
    result.status = TerrainProviderFetchStatus::Ready;
    if (!this->initialized || !this->config.remote_fetch_enabled ||
        !this->config.download_coverage.permitsTile(
            this->config.coverage_profile, address.zoom, address.x, address.y))
        return result;
    if (!isValidTerrainDatasetId(dataset) || !isValidTerrainTileAddress(address))
    {
        result.status = TerrainProviderFetchStatus::UnsupportedAddress;
        return result;
    }
    const Storage storage = this->storage(this->cache_location->write());
    if (!storage || !storage.folder->present())
    {
        result.status = TerrainProviderFetchStatus::SourceReadError;
        result.error_message = storageProblem();
        return result;
    }
    if (this->config.copernicus_enabled && GlobalTerrainOverview::supports(dataset, address)
        && (GlobalTerrainOverview::available(storage.paths.offline_packages)
            || cascade.upstreams.isEmpty()))
        return result;
    const CacheAccessIndex::PayloadLease lease = storage.folder->index.leasePayload(
            cacheStorageKey(storage, normalizedTilePath(storage, dataset, address)));
    // A normalized cache hit requires no provider-native acquisition.
    if (readNormalizedTile(storage, dataset, address).status == TerrainTileLookupStatus::Ready)
        return result;
    for (const std::unique_ptr<TerrainProvider> &provider : this->providers)
    {
        if (provider->supportsDataset(dataset) && provider->supportsAddress(dataset, address) &&
            provider->tileSourcesAvailableLocally(dataset, address, storage.paths.providers))
            return result;
    }
    if (!cascade.upstreams.isEmpty())
    {
        bool upstream_busy = false;
        const TerrainProviderFetchResult upstream_result = fetchNormalizedFromUpstreams(
            storage, dataset, address, cancel_requested, cascade_trace, &upstream_busy, poll);
        // Still polling: the caller asks again later with the same state.
        if (poll != nullptr && poll->pending)
            return upstream_result;
        // A busy upstream is reachable and will have capacity again soon:
        // fail this attempt (the caller retries) instead of downloading the
        // whole Copernicus source tile over the slow link.
        if (upstream_result.status == TerrainProviderFetchStatus::Ready ||
            upstream_result.status == TerrainProviderFetchStatus::Cancelled ||
            !cascade.allow_direct_fetch || upstream_busy)
            return upstream_result;
    }
    for (const std::unique_ptr<TerrainProvider> &provider : this->providers)
    {
        if (provider->supportsDataset(dataset) && provider->supportsAddress(dataset, address))
            return provider->acquireTileSources(dataset, address,
                                                storage.paths.providers,
                                                cascade.allow_direct_fetch,
                                                cancel_requested);
    }
    return result;
}

bool TerrainData::tileNeedsRemoteAcquisition(const QString &dataset,
                                             const TerrainTileAddress &address) const
{
    const MapCascadeConfig cascade = cascadeConfig();
    if (!isRemoteFetchEnabled())
        return false;
    const Storage storage = this->storage(this->cache_location->read());
    if (!storage)
        return false;
    if (this->config.copernicus_enabled && GlobalTerrainOverview::supports(dataset, address)
        && (GlobalTerrainOverview::available(storage.paths.offline_packages)
            || cascade.upstreams.isEmpty()))
        return false;
    if (isValidTerrainDatasetId(dataset) && isValidTerrainTileAddress(address))
    {
        if (!this->config.download_coverage.permitsTile(
                this->config.coverage_profile, address.zoom, address.x, address.y))
            return false;
        if (QFileInfo::exists(normalizedTilePath(storage, dataset, address)))
        {
            // In cascade mode validate even an existing file: an invalid
            // normalized tile must be repaired by the remote worker, not
            // handed to the CPU-only response path with no acquisition.
            if (cascade.upstreams.isEmpty() ||
                readNormalizedTile(storage, dataset, address).status == TerrainTileLookupStatus::Ready)
                return false;
        }
    }
    for (const std::unique_ptr<TerrainProvider> &provider : this->providers)
    {
        if (provider->supportsDataset(dataset) && provider->supportsAddress(dataset, address) &&
            provider->tileSourcesAvailableLocally(dataset, address, storage.paths.providers))
            return false;
    }
    return true;
}

bool TerrainData::elevationNeedsRemoteAcquisition(const QString &dataset,
                                                  double latitude_deg,
                                                  double longitude_deg) const
{
    if (!isRemoteFetchEnabled())
        return false;
    if (!isValidWgs84Coordinate(latitude_deg, longitude_deg))
        return true;
    // The first provider-backed address visited by sampleElevation(), exactly
    // as acquireElevationSources() selects it.
    for (int zoom = TerrainTileMaximumZoom; zoom >= 0; --zoom)
    {
        const std::optional<TerrainGridPosition> position =
            terrainGridPosition(latitude_deg, longitude_deg, zoom);
        if (!position.has_value())
            continue;
        for (const std::unique_ptr<TerrainProvider> &provider : this->providers)
        {
            if (provider->supportsDataset(dataset) &&
                provider->supportsAddress(dataset, position->address))
                return tileNeedsRemoteAcquisition(dataset, position->address);
        }
    }
    return true;
}

bool TerrainData::gridNeedsRemoteAcquisition(const TerrainAnalysisGridRequest &request) const
{
    if (!isRemoteFetchEnabled())
        return false;
    const Storage storage = this->storage(this->cache_location->read());
    if (!storage)
        return false;
    if (isValidTerrainDatasetId(request.dataset) && !permitsGridAcquisition(request))
        return false;
    for (const std::unique_ptr<TerrainProvider> &provider : this->providers)
    {
        if (provider->supportsDataset(request.dataset) &&
            provider->gridSourcesAvailableLocally(request, storage.paths.providers))
            return false;
    }
    return true;
}

TerrainTileLookupResult TerrainData::terrainTile(const QString &dataset,
                                                  const TerrainTileAddress &address,
                                                  bool allow_remote_fetch) const
{
    TerrainTileLookupResult result;

    if (!this->config.enabled)
    {
        result.status = TerrainTileLookupStatus::Disabled;
        result.error_message = QStringLiteral("Terrain subsystem is disabled");
        return result;
    }
    if (!this->initialized)
    {
        result.status = TerrainTileLookupStatus::NotInitialized;
        result.error_message = QStringLiteral("Terrain subsystem is not initialized");
        return result;
    }
    if (!isValidTerrainDatasetId(dataset))
    {
        result.status = TerrainTileLookupStatus::InvalidDataset;
        result.error_message = QStringLiteral("Invalid terrain dataset identifier");
        return result;
    }
    if (!isValidTerrainTileAddress(address))
    {
        result.status = TerrainTileLookupStatus::InvalidAddress;
        result.error_message = QStringLiteral("Invalid normalized terrain tile address");
        return result;
    }

    // Tiles that are there do not wait while writing is paused.
    {
        const Storage storage = this->storage(this->cache_location->read());
        if (!storage)
        {
            result.status = TerrainTileLookupStatus::TileReadError;
            result.error_message = storageProblem();
            return result;
        }
        if (this->config.copernicus_enabled)
        {
            const std::optional<TerrainTileLookupResult> overview = GlobalTerrainOverview::read(
                storage.paths.offline_packages, dataset, address);
            if (overview.has_value())
                return overview.value();
        }
        result = readNormalizedTile(storage, dataset, address);
    }
    if (result.status == TerrainTileLookupStatus::Ready ||
        result.status == TerrainTileLookupStatus::TileReadError)
    {
        return result;
    }

    const Storage storage = this->storage(this->cache_location->write());
    if (!storage)
    {
        result.status = TerrainTileLookupStatus::TileReadError;
        result.error_message = storageProblem();
        return result;
    }
    const CacheAccessIndex::PayloadLease lease = storage.folder->index.leasePayload(
        cacheStorageKey(storage, normalizedTilePath(storage, dataset, address)));

    const bool initial_tile_was_corrupt =
        result.status == TerrainTileLookupStatus::CorruptTile;
    const TerrainTileLookupResult initial_corrupt_result = result;

    const QString normalized_path = normalizedTilePath(storage, dataset, address);
    const QFileInfo normalized_file_info(normalized_path);
    if (!ensureNormalizedTileDirectory(storage, normalized_file_info.absolutePath(),
                                       &result.error_message))
    {
        result.status = TerrainTileLookupStatus::TileReadError;
        return result;
    }

    QLockFile normalized_lock(normalized_path + QStringLiteral(".lock"));
    normalized_lock.setStaleLockTime(NormalizedTileStaleLockMs);
    if (!normalized_lock.tryLock(NormalizedTileLockTimeoutMs))
    {
        result.status = TerrainTileLookupStatus::ProviderError;
        result.error_message =
            QStringLiteral("Timed out waiting for normalized terrain cache fill: %1")
                .arg(normalized_path);
        return result;
    }

    // Another request/process may have filled or repaired this tile while this request
    // waited for the per-tile lock. Different XYZ tiles remain free to fill concurrently.
    result = readNormalizedTile(storage, dataset, address);
    if (result.status == TerrainTileLookupStatus::Ready ||
        result.status == TerrainTileLookupStatus::TileReadError)
    {
        return result;
    }

    const bool locked_tile_was_corrupt =
        result.status == TerrainTileLookupStatus::CorruptTile;
    const TerrainTileLookupResult locked_corrupt_result = result;

    const TerrainTileLookupResult fetched_result =
        fetchAndStoreNormalizedTile(storage, dataset, address, allow_remote_fetch);
    if (fetched_result.status == TerrainTileLookupStatus::Ready)
        return fetched_result;

    if (locked_tile_was_corrupt)
    {
        result = locked_corrupt_result;
        if (!fetched_result.error_message.isEmpty())
        {
            result.error_message +=
                QStringLiteral("; automatic cache repair failed: %1")
                    .arg(fetched_result.error_message);
        }
        return result;
    }

    if (initial_tile_was_corrupt)
    {
        result = initial_corrupt_result;
        if (!fetched_result.error_message.isEmpty())
        {
            result.error_message +=
                QStringLiteral("; automatic cache repair failed: %1")
                    .arg(fetched_result.error_message);
        }
        return result;
    }

    return fetched_result;
}

TerrainTileLookupResult TerrainData::readNormalizedTile(
    const Storage &storage, const QString &dataset, const TerrainTileAddress &address) const
{
    TerrainTileLookupResult result;
    const QString path = normalizedTilePath(storage, dataset, address);
    const CacheAccessIndex::PayloadLease lease = storage.folder->index.leasePayload(
            cacheStorageKey(storage, path));
    const QFileInfo file_info(path);
    if (!file_info.exists())
    {
        result.status = TerrainTileLookupStatus::TileUnavailable;
        result.error_message = QStringLiteral("Normalized terrain tile is not cached");
        return result;
    }
    if (!file_info.isFile() || !file_info.isReadable())
    {
        result.status = TerrainTileLookupStatus::TileReadError;
        result.error_message = QStringLiteral("Normalized terrain tile is not a readable file: %1")
                                   .arg(path);
        return result;
    }

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
    {
        result.status = TerrainTileLookupStatus::TileReadError;
        result.error_message = QStringLiteral("Failed to read normalized terrain tile %1: %2")
                                   .arg(path, file.errorString());
        return result;
    }

    // Normalized tiles have a fixed 65x65 uint16 payload and at most a
    // 128-byte dataset identifier. Never read an arbitrarily large cache file.
    constexpr qint64 maximum_normalized_tile_bytes =
        MaximumCanonicalTerrainTileBytes;
    if (file.size() > maximum_normalized_tile_bytes)
    {
        result.status = TerrainTileLookupStatus::CorruptTile;
        result.error_message = QStringLiteral("Normalized terrain tile exceeds format size limit: %1")
                                   .arg(path);
        return result;
    }
    const QByteArray data = file.read(maximum_normalized_tile_bytes + 1);
    if (data.size() > maximum_normalized_tile_bytes)
    {
        result.status = TerrainTileLookupStatus::CorruptTile;
        result.error_message = QStringLiteral("Normalized terrain tile exceeds format size limit: %1")
                                   .arg(path);
        return result;
    }
    QString decode_error;
    const std::optional<TerrainTile> tile = decodeTerrainTile(data, &decode_error);
    if (!tile.has_value())
    {
        result.status = TerrainTileLookupStatus::CorruptTile;
        result.error_message = QStringLiteral("Failed to decode normalized terrain tile %1: %2")
                                   .arg(path, decode_error);
        return result;
    }
    if (tile->dataset != dataset ||
        tile->address.zoom != address.zoom ||
        tile->address.x != address.x ||
        tile->address.y != address.y)
    {
        result.status = TerrainTileLookupStatus::CorruptTile;
        result.error_message = QStringLiteral(
            "Normalized terrain tile metadata does not match its cache path: %1")
                                   .arg(path);
        return result;
    }

    storage.folder->index.recordAccess(cacheStorageKey(storage, path));
    result.status = TerrainTileLookupStatus::Ready;
    result.data = data;
    result.origin = TerrainDataOrigin::Cache;
    result.source_statistics = tile->source_statistics;
    result.geometric_error = tile->geometric_error;
    return result;
}

TerrainTileLookupResult TerrainData::fetchAndStoreNormalizedTile(
    const Storage &storage, const QString &dataset, const TerrainTileAddress &address,
    bool allow_remote_fetch) const
{
    const MapCascadeConfig cascade = cascadeConfig();
    TerrainTileLookupResult result;
    bool dataset_supported = false;
    bool address_supported = false;
    bool native_sources_cached = false;
    for (const std::unique_ptr<TerrainProvider> &provider : this->providers)
    {
        if (provider->supportsDataset(dataset) && provider->supportsAddress(dataset, address) &&
            provider->tileSourcesAvailableLocally(dataset, address, storage.paths.providers))
        {
            native_sources_cached = true;
            break;
        }
    }
    if (allow_remote_fetch && this->config.remote_fetch_enabled && !native_sources_cached &&
        this->config.download_coverage.permitsTile(
            this->config.coverage_profile, address.zoom, address.x, address.y) &&
        !cascade.upstreams.isEmpty())
    {
        bool upstream_busy = false;
        const TerrainProviderFetchResult acquired = fetchNormalizedFromUpstreams(
            storage, dataset, address, {}, {}, &upstream_busy);
        if (acquired.status == TerrainProviderFetchStatus::Ready)
            return readNormalizedTile(storage, dataset, address);
        // A busy upstream: retry later rather than download the source directly.
        if (!cascade.allow_direct_fetch || upstream_busy)
        {
            result.status = TerrainTileLookupStatus::RemoteFetchError;
            result.error_message = acquired.error_message;
            return result;
        }
    }

    for (const std::unique_ptr<TerrainProvider> &provider : this->providers)
    {
        if (!provider->supportsDataset(dataset))
            continue;

        dataset_supported = true;
        if (!provider->supportsAddress(dataset, address))
            continue;

        address_supported = true;
        const TerrainProviderFetchResult provider_result =
            provider->fetchTile(dataset, address, storage.paths.providers,
                                allow_remote_fetch && this->config.remote_fetch_enabled &&
                                cascade.allow_direct_fetch &&
                                this->config.download_coverage.permitsTile(
                                    this->config.coverage_profile, address.zoom,
                                    address.x, address.y));
        if (provider_result.status == TerrainProviderFetchStatus::SourceUnavailable ||
            provider_result.status == TerrainProviderFetchStatus::UnsupportedAddress)
        {
            continue;
        }
        if (provider_result.status == TerrainProviderFetchStatus::NetworkError ||
            provider_result.status == TerrainProviderFetchStatus::Cancelled)
        {
            result.status = TerrainTileLookupStatus::RemoteFetchError;
            result.error_message = provider_result.error_message;
            return result;
        }
        if (provider_result.status != TerrainProviderFetchStatus::Ready ||
            !provider_result.tile.has_value())
        {
            result.status = TerrainTileLookupStatus::ProviderError;
            result.error_message = provider_result.error_message.isEmpty()
                ? QStringLiteral("Terrain provider %1 failed: %2")
                      .arg(provider->providerId(),
                           terrainProviderFetchStatusId(provider_result.status))
                : provider_result.error_message;
            return result;
        }

        QString encode_error;
        TerrainTile tile = provider_result.tile.value();
        tile.source_statistics = provider_result.source_statistics;
        tile.geometric_error = provider_result.geometric_error;
        const QByteArray encoded = encodeTerrainTile(tile, &encode_error);
        if (encoded.isEmpty())
        {
            result.status = TerrainTileLookupStatus::ProviderError;
            result.error_message = QStringLiteral("Failed to encode normalized terrain tile from provider %1: %2")
                                       .arg(provider->providerId(), encode_error);
            return result;
        }

        const QString path = normalizedTilePath(storage, dataset, address);
        const QFileInfo file_info(path);
        if (!ensureNormalizedTileDirectory(storage, file_info.absolutePath(),
                                           &result.error_message))
        {
            result.status = TerrainTileLookupStatus::TileReadError;
            return result;
        }

        const CacheDiskWriteReservation reservation = reserveCacheDiskWrite(
            std::filesystem::path(file_info.absolutePath().toStdU16String()),
            std::uint64_t(encoded.size()));
        if (!reservation)
        {
            result.status = TerrainTileLookupStatus::TileReadError;
            result.error_message = QStringLiteral("Insufficient or unavailable cache disk space for normalized terrain");
            return result;
        }
        QSaveFile file(path);
        if (!file.open(QIODevice::WriteOnly))
        {
            result.status = TerrainTileLookupStatus::TileReadError;
            result.error_message = QStringLiteral("Failed to create normalized terrain tile %1: %2")
                                       .arg(path, file.errorString());
            return result;
        }
        if (file.write(encoded) != encoded.size())
        {
            result.status = TerrainTileLookupStatus::TileReadError;
            result.error_message = QStringLiteral("Failed to write normalized terrain tile %1: %2")
                                       .arg(path, file.errorString());
            file.cancelWriting();
            return result;
        }
        if (!file.commit())
        {
            result.status = TerrainTileLookupStatus::TileReadError;
            result.error_message = QStringLiteral("Failed to commit normalized terrain tile %1: %2")
                                       .arg(path, file.errorString());
            return result;
        }

        storage.folder->index.recordPublished(cacheStorageKey(storage, path), std::uint64_t(encoded.size()));
        result.status = TerrainTileLookupStatus::Ready;
        result.data = encoded;
        result.origin = provider_result.origin;
        result.source_statistics = provider_result.source_statistics;
        result.geometric_error = provider_result.geometric_error;
        return result;
    }

    result.status = TerrainTileLookupStatus::TileUnavailable;
    if (!dataset_supported)
    {
        result.error_message = QStringLiteral(
            "No terrain provider supports dataset '%1'").arg(dataset);
    }
    else if (!address_supported)
    {
        result.error_message = QStringLiteral(
            "Terrain provider does not generate this normalized zoom level for dataset '%1'")
                                   .arg(dataset);
    }
    else
    {
        result.error_message = QStringLiteral(
            "Terrain provider has no available source data for this normalized tile and dataset '%1'")
                                   .arg(dataset);
    }
    return result;
}

TerrainProviderFetchResult TerrainData::acquireElevationSources(
    const QString &dataset, double latitude_deg, double longitude_deg,
    const std::shared_ptr<std::atomic_bool> &cancel_requested,
    TerrainCascadePoll *poll) const
{
    if (poll != nullptr) poll->pending = false;
    TerrainProviderFetchResult result;
    result.status = TerrainProviderFetchStatus::Ready;
    if (!this->initialized || !this->config.remote_fetch_enabled ||
        !isValidWgs84Coordinate(latitude_deg, longitude_deg))
        return result;

    // Match the first provider-backed address visited by sampleElevation.
    // Cached lower-resolution tiles remain available to its CPU-only fallback.
    for (int zoom = TerrainTileMaximumZoom; zoom >= 0; --zoom)
    {
        const std::optional<TerrainGridPosition> position =
            terrainGridPosition(latitude_deg, longitude_deg, zoom);
        if (!position.has_value())
            continue;
        for (const std::unique_ptr<TerrainProvider> &provider : this->providers)
        {
            if (provider->supportsDataset(dataset) &&
                provider->supportsAddress(dataset, position->address))
                return acquireTileSources(dataset, position->address, cancel_requested, {}, poll);
        }
    }
    return result;
}

TerrainElevationLookupResult TerrainData::sampleElevation(
    const QString &dataset,
    double latitude_deg,
    double longitude_deg,
    std::optional<TerrainVerticalDatum> requested_vertical_datum,
    bool allow_remote_fetch) const
{
    TerrainElevationLookupResult result;
    result.requested_vertical_datum = requested_vertical_datum;

    if (!this->config.enabled)
    {
        result.status = TerrainElevationLookupStatus::Disabled;
        result.error_message = QStringLiteral("Terrain subsystem is disabled");
        return result;
    }
    if (!this->initialized)
    {
        result.status = TerrainElevationLookupStatus::NotInitialized;
        result.error_message = QStringLiteral("Terrain subsystem is not initialized");
        return result;
    }
    if (!isValidTerrainDatasetId(dataset))
    {
        result.status = TerrainElevationLookupStatus::InvalidDataset;
        result.error_message = QStringLiteral("Invalid terrain dataset identifier");
        return result;
    }
    if (requested_vertical_datum.has_value() &&
        !isRequestableTerrainVerticalDatum(requested_vertical_datum.value()))
    {
        result.status = TerrainElevationLookupStatus::InvalidVerticalDatum;
        result.error_message = QStringLiteral(
            "Requested vertical datum '%1' cannot be used as a terrain output datum")
                                   .arg(terrainVerticalDatumId(requested_vertical_datum.value()));
        return result;
    }
    if (!isValidWgs84Coordinate(latitude_deg, longitude_deg))
    {
        result.status = TerrainElevationLookupStatus::InvalidCoordinate;
        result.error_message = QStringLiteral("Terrain coordinate must be finite WGS84 latitude/longitude");
        return result;
    }
    if (latitude_deg < -WebMercatorMaximumLatitudeDeg ||
        latitude_deg > WebMercatorMaximumLatitudeDeg)
    {
        result.status = TerrainElevationLookupStatus::OutsideCoverage;
        result.error_message = QStringLiteral("Coordinate lies outside normalized Web-Mercator terrain coverage");
        return result;
    }

    bool saw_no_data = false;
    std::optional<TerrainTileAddress> no_data_address;
    const int minimum_zoom = dataset == GlobalTerrainOverview::Dataset
        ? GlobalTerrainOverview::MaximumZoom + 1 : 0;
    for (int zoom = TerrainTileMaximumZoom; zoom >= minimum_zoom; --zoom)
    {
        const std::optional<TerrainGridPosition> grid_position =
            terrainGridPosition(latitude_deg, longitude_deg, zoom);
        if (!grid_position.has_value())
            continue;

        const TerrainTileLookupResult tile_result =
            terrainTile(dataset, grid_position->address, allow_remote_fetch);
        if (tile_result.status == TerrainTileLookupStatus::TileUnavailable)
            continue;

        result.tile_address = grid_position->address;
        if (tile_result.status == TerrainTileLookupStatus::TileReadError)
        {
            result.status = TerrainElevationLookupStatus::TileReadError;
            result.error_message = tile_result.error_message;
            return result;
        }
        if (tile_result.status == TerrainTileLookupStatus::CorruptTile)
        {
            result.status = TerrainElevationLookupStatus::CorruptTile;
            result.error_message = tile_result.error_message;
            return result;
        }
        if (tile_result.status == TerrainTileLookupStatus::RemoteFetchError)
        {
            result.status = TerrainElevationLookupStatus::RemoteFetchError;
            result.error_message = tile_result.error_message;
            return result;
        }
        if (tile_result.status == TerrainTileLookupStatus::ProviderError)
        {
            result.status = TerrainElevationLookupStatus::ProviderError;
            result.error_message = tile_result.error_message;
            return result;
        }
        if (tile_result.status != TerrainTileLookupStatus::Ready)
        {
            result.status = TerrainElevationLookupStatus::TileUnavailable;
            result.error_message = tile_result.error_message;
            return result;
        }

        QString decode_error;
        const std::optional<TerrainTile> tile = decodeTerrainTile(tile_result.data, &decode_error);
        if (!tile.has_value())
        {
            result.status = TerrainElevationLookupStatus::CorruptTile;
            result.error_message = QStringLiteral(
                "Validated normalized terrain tile could not be decoded for point sampling: %1")
                                       .arg(decode_error);
            return result;
        }

        const std::optional<double> elevation_m =
            bilinearElevation(tile.value(), grid_position->column, grid_position->row);
        if (!elevation_m.has_value())
        {
            saw_no_data = true;
            if (!no_data_address.has_value())
                no_data_address = grid_position->address;
            continue;
        }

        TerrainElevationSample sample;
        sample.elevation_m = elevation_m.value();
        sample.dataset = tile->dataset;
        sample.nominal_resolution_m = tile->nominal_resolution_m;
        sample.vertical_datum = tile->vertical_datum;
        sample.source_vertical_datum = tile->vertical_datum;
        sample.origin = tile_result.origin;
        result.source_vertical_datum = tile->vertical_datum;

        if (requested_vertical_datum.has_value() &&
            requested_vertical_datum.value() != tile->vertical_datum)
        {
            result.status = TerrainElevationLookupStatus::VerticalDatumConversionUnavailable;
            result.error_message = QStringLiteral(
                "Terrain source datum is %1, but %2 was requested. "
                "No vertical datum transformation model is configured; AOWIS will not apply an "
                "implicit or constant height offset")
                                       .arg(verticalDatumDiagnosticLabel(tile->vertical_datum),
                                            verticalDatumDiagnosticLabel(
                                                requested_vertical_datum.value()));
            return result;
        }

        if (!isValidTerrainElevationSample(sample))
        {
            result.status = TerrainElevationLookupStatus::CorruptTile;
            result.error_message = QStringLiteral("Normalized terrain tile produced invalid elevation metadata: %1")
                                       .arg(normalizedTilePath(tile->dataset, grid_position->address));
            return result;
        }

        result.status = TerrainElevationLookupStatus::Ready;
        result.sample = sample;
        result.error_message.clear();
        return result;
    }

    if (saw_no_data)
    {
        result.tile_address = no_data_address;
        result.status = TerrainElevationLookupStatus::NoData;
        result.error_message = QStringLiteral("Available terrain tiles contain no elevation sample for this coordinate");
    }
    else
    {
        result.tile_address.reset();
        result.status = TerrainElevationLookupStatus::TileUnavailable;
        result.error_message = QStringLiteral("No normalized terrain tile is available for this coordinate and dataset");
    }
    return result;
}

QString TerrainData::resolveCacheDirectory(const Config &config)
{
    const QString configured_directory = config.cache_directory.trimmed();
    if (!configured_directory.isEmpty())
        return QDir::cleanPath(configured_directory);

    QString base_directory = config.cache_base_directory.trimmed();
    if (base_directory.isEmpty())
        base_directory = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);

    if (base_directory.trimmed().isEmpty())
        return QString();

    return QDir::cleanPath(QDir(base_directory).filePath(QStringLiteral("terrain")));
}

bool TerrainData::ensureNormalizedTileDirectory(const Storage &storage, const QString &path,
                                                QString *error_message) const
{
    if (!storage.folder->present())
    {
        if (error_message != nullptr)
            *error_message = storageProblem();
        return false;
    }
    QMutexLocker locker(&this->normalized_directory_mutex);

    const QFileInfo existing_info(path);
    if (existing_info.exists())
    {
        if (existing_info.isDir())
            return true;

        if (error_message != nullptr)
        {
            *error_message = QStringLiteral(
                "Normalized terrain cache path exists but is not a directory: %1")
                                 .arg(path);
        }
        return false;
    }

    QDir directory;
    if (directory.mkpath(path))
        return true;

    // A filesystem watcher, antivirus product or another process may have
    // created the directory between the existence check and mkpath(). Treat a
    // directory that exists after the failed call as success.
    const QFileInfo final_info(path);
    if (final_info.exists() && final_info.isDir())
        return true;

    if (error_message != nullptr)
    {
        *error_message = QStringLiteral(
            "Failed to create normalized terrain cache directory: %1")
                             .arg(path);
    }
    return false;
}

bool TerrainData::ensureStorageDirectory(const QString &path, const QString &description,
                                         QString *error_message) const
{
    QDir directory;
    if (!directory.mkpath(path))
    {
        if (error_message != nullptr)
        {
            *error_message = QStringLiteral("Failed to create %1 directory: %2")
                                 .arg(description, path);
        }
        return false;
    }

    const QFileInfo info(path);
    if (!info.exists() || !info.isDir())
    {
        if (error_message != nullptr)
        {
            *error_message = QStringLiteral("%1 path is not a directory: %2")
                                 .arg(description, path);
        }
        return false;
    }
    if (!info.isReadable())
    {
        if (error_message != nullptr)
        {
            *error_message = QStringLiteral("%1 directory is not readable: %2")
                                 .arg(description, path);
        }
        return false;
    }
    if (!info.isWritable())
    {
        if (error_message != nullptr)
        {
            *error_message = QStringLiteral("%1 directory is not writable: %2")
                                 .arg(description, path);
        }
        return false;
    }

    return true;
}

} // namespace Aowis::Map
