#ifndef AOWIS_MAP_TERRAIN_DATA_H
#define AOWIS_MAP_TERRAIN_DATA_H

#include <aowis/map/terrain_tile.h>
#include <aowis/map/cache_location.h>
#include <aowis/map/cache_storage.h>
#include <aowis/map/map_cascade_config.h>
#include <aowis/map/cascade_upstream_health.h>
#include <aowis/map/terrain_provider.h>
#include <aowis/map/download_coverage.h>

#include <QObject>
#include <QUrl>


#include <QByteArray>
#include <QElapsedTimer>
#include <QHash>
#include <QMutex>
#include <QString>
#include <QStringList>
#include <QVector>

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace Aowis::Map
{

enum class TerrainTileLookupStatus
{
    Ready,
    Disabled,
    NotInitialized,
    InvalidDataset,
    InvalidAddress,
    TileUnavailable,
    TileReadError,
    CorruptTile,
    RemoteFetchError,
    ProviderError
};

struct TerrainTileLookupResult
{
    TerrainTileLookupStatus status = TerrainTileLookupStatus::TileUnavailable;
    QByteArray data;
    TerrainDataOrigin origin = TerrainDataOrigin::Unknown;
    QString error_message;
    // Persisted in v2 tiles, including cache hits and cascades. Absence never means zero relief.
    std::optional<TerrainSourceStatistics> source_statistics;
    // Sampled error, not a certified geometric bound.
    std::optional<TerrainGeometricError> geometric_error;
};

QString terrainTileLookupStatusId(TerrainTileLookupStatus status);

enum class TerrainElevationLookupStatus
{
    Ready,
    Disabled,
    NotInitialized,
    InvalidCoordinate,
    InvalidDataset,
    InvalidVerticalDatum,
    VerticalDatumConversionUnavailable,
    OutsideCoverage,
    TileUnavailable,
    TileReadError,
    CorruptTile,
    RemoteFetchError,
    ProviderError,
    NoData
};

struct TerrainElevationLookupResult
{
    TerrainElevationLookupStatus status = TerrainElevationLookupStatus::TileUnavailable;
    std::optional<TerrainElevationSample> sample;
    std::optional<TerrainTileAddress> tile_address;
    std::optional<TerrainVerticalDatum> requested_vertical_datum;
    std::optional<TerrainVerticalDatum> source_vertical_datum;
    QString error_message;
};

QString terrainElevationLookupStatusId(TerrainElevationLookupStatus status);

enum class TerrainCacheDeletionStatus
{
    Deleted,
    Disabled,
    NotInitialized,
    InvalidDataset,
    InvalidRange,
    // At least one file could not be deleted (the others are gone).
    Failed
};

struct TerrainCacheDeletionResult
{
    TerrainCacheDeletionStatus status = TerrainCacheDeletionStatus::Deleted;
    int deleted_count = 0;
    QString error_message;
};

QString terrainCacheDeletionStatusId(TerrainCacheDeletionStatus status);

// Resumable MAP-to-MAP polling of one terrain tile acquisition. With a poll
// state, acquireTileSources() does not sleep while an upstream answers 202:
// it returns with pending set, and the caller calls it again with the same
// state after retry_after_ms, from any thread. The worker thread stays free
// meanwhile. Without a poll state the call polls in place (blocking).
struct TerrainCascadePoll
{
    // Set by the last call: ask again after retry_after_ms.
    bool pending = false;
    int retry_after_ms = 1000;
    // Internal resume position; callers only create and keep the state.
    bool active = false;
    qsizetype upstream_index = 0;
    std::uint64_t generation = 0;
    QElapsedTimer polling;
};

class TerrainProvider;

class TerrainData : public QObject
{
public:
    struct Config
    {
        bool enabled = true;
        bool remote_fetch_enabled = true;
        QString cache_base_directory;
        QString cache_directory;
        QString permanent_data_directory;
        bool copernicus_enabled = true;
        int connect_timeout_seconds = 30;
        int inactivity_timeout_seconds = 120;
        int download_deadline_seconds = 1800;
        // Internal integration-test URL, never loaded from a configuration file.
        QUrl integration_source_url;
        QString coverage_profile;
        DownloadCoverage download_coverage;
        MapCascadeConfig cascade;
        // Used instead of cache_base_directory and cache_directory. The application may change
        // its folder at any time. Not available is an answer, not a failure of
        // initialize().
        std::shared_ptr<CacheLocation> cache_location;
    };

    struct StoragePaths
    {
        QString root;
        QString normalized;
        QString providers;
        QString offline_packages;
    };

    explicit TerrainData(const Config &config, QObject *parent = nullptr);
    ~TerrainData() override;

    bool initialize(QString *error_message);
    // Share the HTTP server identity with raster cascading for loop detection.
    void setCascadeInstanceId(const QByteArray &instance_id);
    // Live cascade reconfiguration (upstreams, credentials, priority, direct
    // fetching, transfer options). Thread-safe: every request reads one
    // consistent snapshot. Changed upstreams or direct-fetch policy cancel
    // cascade downloads in flight and reset upstream cooldowns; cached tiles
    // stay valid.
    void setCascadeConfig(const MapCascadeConfig &cascade);
    MapCascadeConfig cascadeConfig() const;

    bool isEnabled() const;
    bool isInitialized() const;
    bool isRemoteFetchEnabled() const;
    // Empty while the cache location has no folder.
    StoragePaths storagePaths() const;
    // Disk scan: run off the event-loop thread. Permanent packages are excluded.
    TerrainCacheStorageStatistics cacheStorageStatistics() const;
    bool flushCacheAccessIndex();
    // Applies only to ordinary normalized tiles, never native terrain sources.
    bool setCacheStoragePolicy(const CacheStoragePolicy &policy);
    CacheCleanupResult lastCacheCleanup() const;
    // Current normalized format/revision/dataset namespace, or empty if the
    // dataset identifier is invalid. Native sources are not covered by pins.
    std::string cacheProtectionNamespace(const QString &dataset) const;
    bool replaceCacheProtectionGroup(const CacheProtectionGroup &group);
    bool removeCacheProtectionGroup(const std::string &id);
    std::optional<std::vector<CacheProtectionGroup>> cacheProtectionGroups() const;
    QString normalizedTilePath(const QString &dataset,
                               const TerrainTileAddress &address) const;

    // Bulk DEM access for Hydrology. Shared between Map's HTTP and in-process
    // clients. Never creates a separate provider instance/cache in Hydrology.
    TerrainAnalysisGridResult analysisGrid(
        const TerrainAnalysisGridRequest &request,
        bool allow_remote_fetch = true) const;
    TerrainProviderFetchResult acquireGridSources(
        const TerrainAnalysisGridRequest &request,
        const std::shared_ptr<std::atomic_bool> &cancel_requested = {}) const;

    TerrainTileLookupResult terrainTile(const QString &dataset,
                                        const TerrainTileAddress &address,
                                        bool allow_remote_fetch = true) const;
    // Network-only stage used before CPU normalization for uncached tiles.
    TerrainProviderFetchResult acquireTileSources(
        const QString &dataset, const TerrainTileAddress &address,
        const std::shared_ptr<std::atomic_bool> &cancel_requested = {},
        const QByteArray &cascade_trace = {},
        TerrainCascadePoll *poll = nullptr) const;

    // Acquire the highest-resolution point tile sources before CPU-only sampling.
    TerrainProviderFetchResult acquireElevationSources(
        const QString &dataset, double latitude_deg, double longitude_deg,
        const std::shared_ptr<std::atomic_bool> &cancel_requested = {},
        TerrainCascadePoll *poll = nullptr) const;

    // HTTP-thread classification of requests (file metadata only): true when
    // serving the request may first need a provider-native download, so it
    // belongs on the remote-acquisition stage. False when remote fetching is
    // off, coverage forbids downloading, the normalized tile is cached, or a
    // provider confirms that all sources it reads are already available.
    bool tileNeedsRemoteAcquisition(const QString &dataset,
                                    const TerrainTileAddress &address) const;
    bool elevationNeedsRemoteAcquisition(const QString &dataset,
                                         double latitude_deg, double longitude_deg) const;
    bool gridNeedsRemoteAcquisition(const TerrainAnalysisGridRequest &request) const;

    TerrainElevationLookupResult sampleElevation(
        const QString &dataset,
        double latitude_deg,
        double longitude_deg,
        std::optional<TerrainVerticalDatum> requested_vertical_datum = std::nullopt,
        bool allow_remote_fetch = true) const;

    // Every dataset of every registered provider, in provider order. The
    // optional local visual overview expands the advertised minimum zoom.
    // Available before initialize() and while disabled (callers decide exposure).
    QVector<TerrainDatasetInfo> datasets() const;

    TerrainUpstreamActivity upstreamActivity() const;
    void cancelUpstreamDownloads();
    // Reachability, cooldown and learned instance ID per upstream name.
    QHash<QString, CascadeUpstreamState> upstreamHealth() const;
    // Upstreams a terrain acquisition for this visited trace may ask: the
    // usable ones whose known instance is not already in the trace.
    QStringList cascadeCandidates(const QByteArray &cascade_trace) const;
    // True when a request with incoming_trace must not join an acquisition
    // that may ask upstream_names: one of them is waiting for that request
    // (tie-break: see CascadeUpstreamHealth::refusesJoin).
    bool cascadeJoinConflicts(const QStringList &upstream_names,
                              const QByteArray &incoming_trace) const;

    // Cache deletion for one XYZ tile range of one zoom level (the map-tile
    // cache's DELETE semantics: y is clamped to the zoom's rows, x wraps
    // around the antimeridian, a range at least as wide as the zoom covers
    // every column).
    //
    // deleteNormalizedTiles(): the normalized .aowterrain tiles of the range.
    // They are regenerated on the next request, from the provider-native
    // source data when it is still cached.
    TerrainCacheDeletionResult deleteNormalizedTiles(const QString &dataset, int zoom,
                                                     int tile_x_min, int tile_x_max,
                                                     int tile_y_min, int tile_y_max) const;
    // deleteSourceData(): the provider-native source data (e.g. Copernicus
    // GeoTIFF cells) covering the range's geographic area, so regenerated
    // tiles are built from freshly downloaded source data. Source files can
    // be shared with normalized tiles outside the range; those simply
    // download it again when they are next regenerated.
    TerrainCacheDeletionResult deleteSourceData(const QString &dataset, int zoom,
                                                int tile_x_min, int tile_x_max,
                                                int tile_y_min, int tile_y_max);

private:
    // Shared validation of the deletion entry points; nullopt when valid.
    std::optional<TerrainCacheDeletionResult> rejectCacheDeletion(
        const QString &dataset, int zoom, int tile_x_min, int tile_x_max,
        int tile_y_min, int tile_y_max) const;
    // Coverage for analysis-grid acquisition, evaluated at the dataset's
    // maximum normalized zoom (the tier governing native-resolution data).
    bool permitsGridAcquisition(const TerrainAnalysisGridRequest &request) const;
    static QString resolveCacheDirectory(const Config &config);
    // The folder during one operation, and where its parts are. Without a
    // folder it is false.
    struct Storage
    {
        CacheFolderUse folder;
        StoragePaths paths;
        explicit operator bool() const { return bool(this->folder); }
    };
    Storage storage(const CacheFolderUse &folder) const;
    QString storageProblem() const;
    static QString normalizedTilePath(const Storage &storage, const QString &dataset,
                                      const TerrainTileAddress &address);
    bool ensureStorageDirectory(const QString &path, const QString &description,
                                QString *error_message) const;
    bool ensureNormalizedTileDirectory(const Storage &storage, const QString &path,
                                       QString *error_message) const;
    TerrainTileLookupResult readNormalizedTile(const Storage &storage, const QString &dataset,
                                               const TerrainTileAddress &address) const;
    TerrainProviderFetchResult fetchNormalizedFromUpstreams(
        const Storage &storage, const QString &dataset, const TerrainTileAddress &address,
        const std::shared_ptr<std::atomic_bool> &cancel_requested,
        const QByteArray &cascade_trace, bool *upstream_busy,
        TerrainCascadePoll *poll = nullptr) const;
    TerrainTileLookupResult fetchAndStoreNormalizedTile(const Storage &storage, const QString &dataset,
                                                        const TerrainTileAddress &address,
                                                        bool allow_remote_fetch) const;

    Config config; // config.cascade is the initial value only; see cascade_config.
    mutable QMutex cascade_config_mutex;
    MapCascadeConfig cascade_config;
    QByteArray cascade_instance_id;
    // Exponential cooldowns of unreachable upstreams and learned instance
    // IDs; thread-safe, updated by const acquisition paths.
    mutable CascadeUpstreamHealth upstream_health;
    std::atomic_uint64_t cascade_cancel_generation{0};
    mutable std::atomic_int cascade_active{0};
    std::shared_ptr<CacheLocation> cache_location;
    static std::string cacheStorageKey(const Storage &storage, const QString &path);
    std::vector<std::unique_ptr<TerrainProvider>> providers;
    mutable QMutex normalized_directory_mutex;
    bool initialized = false;
};

} // namespace Aowis::Map

#endif // AOWIS_MAP_TERRAIN_DATA_H
