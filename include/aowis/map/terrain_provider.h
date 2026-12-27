#ifndef AOWIS_MAP_TERRAIN_PROVIDER_H
#define AOWIS_MAP_TERRAIN_PROVIDER_H

#include <aowis/map/terrain_dataset.h>
#include <aowis/map/terrain_geometric_error.h>
#include <aowis/map/terrain_tile.h>

#include <QString>
#include <QVector>

#include <optional>
#include <atomic>
#include <memory>
#include <cstdint>

namespace Aowis::Map
{

enum class TerrainProviderFetchStatus
{
    Ready,
    UnsupportedDataset,
    UnsupportedAddress,
    SourceUnavailable,
    NetworkError,
    SourceReadError,
    ConversionError,
    Cancelled
};

struct TerrainUpstreamActivity
{
    int active = 0;
    int queued = 0;
};

struct TerrainProviderFetchResult
{
    TerrainProviderFetchStatus status = TerrainProviderFetchStatus::SourceUnavailable;
    std::optional<TerrainTile> tile;
    TerrainDataOrigin origin = TerrainDataOrigin::Unknown;
    QString error_message;
    std::optional<TerrainSourceStatistics> source_statistics;
    std::optional<TerrainGeometricError> geometric_error;
};

QString terrainProviderFetchStatusId(TerrainProviderFetchStatus status);

// A geographic box in degrees. Longitudes are unwrapped: a box crossing the
// antimeridian has west_deg < -180 or east_deg > 180 (west_deg < east_deg
// always), so a provider never has to guess which way round a box goes.
struct TerrainGeographicBox
{
    double west_deg = 0.0;
    double south_deg = 0.0;
    double east_deg = 0.0;
    double north_deg = 0.0;
};

// Source-precision DEM window sampled at georeferenced cell centres. Map owns
// providers/cache; callers may define an analysis grid or request the native
// source lattice. Neither mode reads normalized renderer heightfields.
struct TerrainAnalysisGridRequest
{
    QString dataset;
    TerrainGeographicBox bounds;
    int columns = 0;
    int rows = 0;
    // Native mode snaps the requested bounds to the provider's source lattice.
    // columns/rows are the maximum permitted output dimensions in this mode.
    bool native_aligned = false;
};

// Coordinates denote sample centres, not the north-west cell corner.
// Positive steps; rows advance south, columns advance east (EPSG:4326).
struct TerrainNativeGridGeometry
{
    double first_longitude_deg = 0.0;
    double first_latitude_deg = 0.0;
    double step_lon_deg = 0.0;
    double step_lat_deg = 0.0;
    int columns = 0;
    int rows = 0;
};

struct TerrainAnalysisGridResult
{
    TerrainProviderFetchStatus status = TerrainProviderFetchStatus::SourceUnavailable;
    QVector<float> elevations_m; // north-to-south, row-major; missing samples are NaN
    TerrainVerticalDatum vertical_datum = TerrainVerticalDatum::Unknown;
    TerrainDataOrigin origin = TerrainDataOrigin::Unknown;
    QString error_message;
    std::optional<TerrainNativeGridGeometry> native_geometry;
};

struct TerrainSourceDeletionResult
{
    // False when at least one covered source file could not be deleted; the
    // files that could be deleted are gone regardless (deleted_count).
    bool ok = true;
    int deleted_count = 0;
    QString error_message;
};

class TerrainProvider
{
public:
    virtual ~TerrainProvider();

    virtual QString providerId() const = 0;
    // The datasets this provider serves, with their native resolution and
    // generated zoom range (GET /terrain/v1/datasets).
    virtual QVector<TerrainDatasetInfo> datasets() const = 0;
    virtual bool supportsDataset(const QString &dataset) const = 0;
    virtual bool supportsAddress(const QString &dataset,
                                 const TerrainTileAddress &address) const = 0;
    // Acquisition-only stage for a normalized tile. Implementations may fetch
    // provider-native sources but must not normalize the tile here.
    virtual TerrainProviderFetchResult acquireTileSources(
        const QString &dataset, const TerrainTileAddress &address,
        const QString &provider_cache_directory, bool allow_remote_fetch,
        const std::shared_ptr<std::atomic_bool> &cancel_requested = {})
    {
        Q_UNUSED(cancel_requested);
        Q_UNUSED(dataset);
        Q_UNUSED(address);
        Q_UNUSED(provider_cache_directory);
        Q_UNUSED(allow_remote_fetch);
        TerrainProviderFetchResult result;
        result.status = TerrainProviderFetchStatus::Ready;
        return result;
    }
    virtual TerrainProviderFetchResult fetchTile(const QString &dataset,
                                                 const TerrainTileAddress &address,
                                                 const QString &provider_cache_directory,
                                                 bool allow_remote_fetch) = 0;
    // Acquire exactly the native source cells sampled by an analysis grid,
    // without allocating its output or reading raster pixels.
    virtual TerrainProviderFetchResult acquireGridSources(
        const TerrainAnalysisGridRequest &request,
        const QString &provider_cache_directory, bool allow_remote_fetch,
        const std::shared_ptr<std::atomic_bool> &cancel_requested = {})
    {
        Q_UNUSED(cancel_requested);
        Q_UNUSED(request);
        Q_UNUSED(provider_cache_directory);
        Q_UNUSED(allow_remote_fetch);
        TerrainProviderFetchResult result;
        result.status = TerrainProviderFetchStatus::Ready;
        return result;
    }
    virtual TerrainAnalysisGridResult fetchAnalysisGrid(
        const TerrainAnalysisGridRequest &request,
        const QString &provider_cache_directory, bool allow_remote_fetch) = 0;
    // HTTP-thread classification: true only when every provider-native source
    // the request reads is already on disk or confirmed absent upstream, so no
    // acquisition stage is needed. Must be cheap (file metadata only). The
    // conservative default sends every uncached request to the remote stage.
    virtual bool tileSourcesAvailableLocally(const QString &dataset,
                                             const TerrainTileAddress &address,
                                             const QString &provider_cache_directory) const
    {
        Q_UNUSED(dataset);
        Q_UNUSED(address);
        Q_UNUSED(provider_cache_directory);
        return false;
    }
    virtual bool gridSourcesAvailableLocally(const TerrainAnalysisGridRequest &request,
                                             const QString &provider_cache_directory) const
    {
        Q_UNUSED(request);
        Q_UNUSED(provider_cache_directory);
        return false;
    }
    virtual TerrainUpstreamActivity upstreamActivity() const = 0;
    virtual void cancelUpstreamDownloads() = 0;
    // Deletes the provider-native source files of `dataset` (downloaded
    // rasters below provider_cache_directory) that cover any part of `box`,
    // and forgets any "source confirmed unavailable" state for them, so the
    // next normalization of that area fetches the source again (when remote
    // fetching is enabled). Files being filled right now are left alone:
    // they are fresh by definition.
    virtual TerrainSourceDeletionResult deleteSourceData(const QString &dataset,
                                                         const TerrainGeographicBox &box,
                                                         const QString &provider_cache_directory) = 0;
};

} // namespace Aowis::Map

#endif // AOWIS_MAP_TERRAIN_PROVIDER_H
