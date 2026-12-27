#include "copernicus_terrain_provider.h"
#include "copernicus_download_validation.h"
#include "copernicus_resume_state.h"
#include "copernicus_source_publish.h"
#include "copernicus_decoded_block_cache.h"
#include "terrain_geometric_error_accumulator.h"

#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QLockFile>
#include <QMutexLocker>
#include <QMetaObject>
#include <QPointer>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSaveFile>
#include <QSet>
#include <QTimer>
#include <QUrl>

#include <tiffio.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <numbers>
#include <vector>

namespace Aowis::Map
{
namespace
{
constexpr int CopernicusMinimumNormalizedZoom = 8;
constexpr int CopernicusMaximumNormalizedZoom = 14;
constexpr double CopernicusNominalResolutionM = 30.0;
// Timeouts are configured per provider instance to accommodate slow connections.
constexpr int ProviderSourceLockTimeoutMs = 180000;
constexpr int ProviderSourceMinimumStaleLockMs = 10 * 60 * 1000;
constexpr int ProviderSourceLockGraceMs = 60 * 1000;
constexpr qint64 MaximumSourceDownloadBytes = 256LL * 1024LL * 1024LL;
constexpr qsizetype MaximumDecodedRasterBlockCacheBytes = 32LL * 1024LL * 1024LL;
// An analysis grid may read at most this many 1 x 1 degree source cells. This
// bounds the upstream volume and the simultaneously open GeoTIFFs per request.
constexpr int MaximumAnalysisGridSourceCells = 16;
// GLO-30 rows are always 1 arc second; columns widen to 10 arc seconds (360
// per cell) near the poles. Interpolation and nearest-pixel rounding can read
// the first column of the east neighbour or the first row of the south one.
constexpr double SourceNeighbourLongitudeMarginDeg = 1.0 / 360.0;
constexpr double SourceNeighbourLatitudeMarginDeg = 1.0 / 3600.0;
// Upper bounds of half a GLO-30 pixel: columns are at most 6" wide (above
// 85 deg), rows are always 1". A cell's pixel footprints reach this far
// beyond its west and north edges (RasterPixelIsPoint).
constexpr double MaximumSourceHalfPixelLongitudeDeg = 0.5 * 6.0 / 3600.0;
constexpr double MaximumSourceHalfPixelLatitudeDeg = 0.5 / 3600.0;
// GeoTIFF tags and keys (OGC GeoTIFF 1.1), read without libgeotiff.
constexpr uint32_t GeoTiffModelPixelScaleTag = 33550;
constexpr uint32_t GeoTiffModelTiepointTag = 33922;
constexpr uint32_t GeoTiffGeoKeyDirectoryTag = 34735;
constexpr uint16_t GeoTiffRasterTypeGeoKey = 1025;
constexpr uint16_t GeoTiffRasterPixelIsArea = 1;
constexpr uint16_t GeoTiffRasterPixelIsPoint = 2;

const QString CopernicusDataset = QStringLiteral("copernicus-glo30");
const QString CopernicusBaseUrl = QStringLiteral("https://copernicus-dem-30m.s3.amazonaws.com");

struct CopernicusSourceAddress
{
    int south_deg = 0;
    int west_deg = 0;
};

enum class SourceLoadStatus
{
    Ready,
    Unavailable,
    NetworkError,
    ReadError,
    Cancelled
};

struct SourceLoadResult
{
    SourceLoadStatus status = SourceLoadStatus::Unavailable;
    QString path;
    bool downloaded = false;
    bool source_confirmed_unavailable = false;
    QString error_message;
};

QString latitudeToken(int south_deg)
{
    const QChar hemisphere = south_deg >= 0 ? QChar('N') : QChar('S');
    return QStringLiteral("%1%2_00")
        .arg(hemisphere)
        .arg(std::abs(south_deg), 2, 10, QChar('0'));
}

QString longitudeToken(int west_deg)
{
    const QChar hemisphere = west_deg >= 0 ? QChar('E') : QChar('W');
    return QStringLiteral("%1%2_00")
        .arg(hemisphere)
        .arg(std::abs(west_deg), 3, 10, QChar('0'));
}

QString sourceTileBaseName(const CopernicusSourceAddress &address)
{
    return QStringLiteral("Copernicus_DSM_COG_10_%1_%2_DEM")
        .arg(latitudeToken(address.south_deg), longitudeToken(address.west_deg));
}

QString sourceTileCachePath(const QString &provider_cache_directory,
                            const CopernicusSourceAddress &address)
{
    return QDir(provider_cache_directory)
        .filePath(QStringLiteral("copernicus/glo30/%1.tif").arg(sourceTileBaseName(address)));
}

QUrl sourceTileUrl(const CopernicusSourceAddress &address)
{
    const QString base_name = sourceTileBaseName(address);
    return QUrl(QStringLiteral("%1/%2/%2.tif").arg(CopernicusBaseUrl, base_name));
}

int sourceWestForLongitude(double longitude_deg)
{
    if (longitude_deg >= 180.0)
        return 179;
    if (longitude_deg <= -180.0)
        return -180;
    return int(std::floor(longitude_deg));
}

int sourceSouthForLatitude(double latitude_deg)
{
    if (latitude_deg <= -90.0)
        return -90;
    if (latitude_deg >= 90.0)
        return 89;

    const double rounded = std::round(latitude_deg);
    if (std::abs(latitude_deg - rounded) <= 1e-12)
        return int(rounded) - 1;
    return int(std::floor(latitude_deg));
}

CopernicusSourceAddress sourceAddressForCoordinate(double latitude_deg,
                                                   double longitude_deg)
{
    CopernicusSourceAddress address;
    address.south_deg = sourceSouthForLatitude(latitude_deg);
    address.west_deg = sourceWestForLongitude(longitude_deg);
    return address;
}

// The source cell west of an unwrapped integer longitude (..., -181, 180, ...).
// Sample boxes of tiles on the antimeridian extend past +-180 deg.
int wrappedSourceWest(int unwrapped_west_deg)
{
    return ((unwrapped_west_deg + 180) % 360 + 360) % 360 - 180;
}

QString sourceAddressKey(const CopernicusSourceAddress &address)
{
    return QStringLiteral("%1:%2").arg(address.south_deg).arg(address.west_deg);
}

void insertSourceAddress(QHash<QString, CopernicusSourceAddress> *addresses,
                         const CopernicusSourceAddress &address)
{
    addresses->insert(sourceAddressKey(address), address);
}

bool sourceCellAvailableLocally(const QString &provider_cache_directory,
                                const CopernicusSourceAddress &address)
{
    const QFileInfo info(sourceTileCachePath(provider_cache_directory, address));
    return info.exists() && info.isFile() && info.isReadable() && info.size() > 0;
}

bool validAnalysisGridRequest(const TerrainAnalysisGridRequest &request)
{
    const TerrainGeographicBox &box = request.bounds;
    return request.columns >= 1 && request.columns <= 512 &&
           request.rows >= 1 && request.rows <= 512 &&
           std::isfinite(box.west_deg) && std::isfinite(box.east_deg) &&
           std::isfinite(box.south_deg) && std::isfinite(box.north_deg) &&
           box.west_deg >= -180.0 && box.east_deg <= 180.0 &&
           box.south_deg >= -85.0 && box.north_deg <= 85.0 &&
           box.west_deg < box.east_deg && box.south_deg < box.north_deg;
}

// The source cells read by fetchAnalysisGrid(): the cell of each output cell
// centre plus the east/south neighbours its nearest pixel can round into.
// Returns false as soon as more than MaximumAnalysisGridSourceCells are needed.
bool analysisGridSourceAddresses(const TerrainAnalysisGridRequest &request,
                                 QHash<QString, CopernicusSourceAddress> *addresses)
{
    const TerrainGeographicBox &box = request.bounds;
    if (request.native_aligned)
    {
        // Acquire source cells intersecting the window plus the possible
        // nearest sample across a source boundary. No raster IO on HTTP thread.
        const int west = qMax(-180, int(std::floor(box.west_deg)));
        const int east = qMin(179, int(std::floor(box.east_deg + MaximumSourceHalfPixelLongitudeDeg)));
        const int south = qMax(-90, int(std::floor(box.south_deg - MaximumSourceHalfPixelLatitudeDeg)));
        const int north = qMin(89, sourceSouthForLatitude(box.north_deg));
        if ((east - west + 1) * (north - south + 1) > MaximumAnalysisGridSourceCells)
            return false;
        for (int y = south; y <= north; ++y)
            for (int x = west; x <= east; ++x)
                insertSourceAddress(addresses, {y, x});
        return true;
    }
    const double longitude_step = (box.east_deg - box.west_deg) / double(request.columns);
    const double latitude_step = (box.north_deg - box.south_deg) / double(request.rows);
    for (int row = 0; row < request.rows; ++row)
    {
        const double latitude = box.north_deg - (double(row) + 0.5) * latitude_step;
        for (int column = 0; column < request.columns; ++column)
        {
            const double longitude = box.west_deg + (double(column) + 0.5) * longitude_step;
            const CopernicusSourceAddress base = sourceAddressForCoordinate(latitude, longitude);
            const bool east = base.west_deg < 179 &&
                longitude - double(base.west_deg) >= 1.0 - SourceNeighbourLongitudeMarginDeg;
            const bool south = base.south_deg > -90 &&
                latitude - double(base.south_deg) <= SourceNeighbourLatitudeMarginDeg;
            insertSourceAddress(addresses, base);
            if (east)
                insertSourceAddress(addresses, {base.south_deg, base.west_deg + 1});
            if (south)
                insertSourceAddress(addresses, {base.south_deg - 1, base.west_deg});
            if (east && south)
                insertSourceAddress(addresses, {base.south_deg - 1, base.west_deg + 1});
            if (addresses->size() > MaximumAnalysisGridSourceCells)
                return false;
        }
    }
    return true;
}

QString analysisGridTooLargeMessage()
{
    return QStringLiteral(
        "Analysis grid reads more than %1 Copernicus 1 x 1 degree source cells; "
        "request smaller adjacent windows").arg(MaximumAnalysisGridSourceCells);
}

bool ensureParentDirectory(const QString &path, QString *error_message)
{
    const QFileInfo file_info(path);
    QDir directory;
    if (directory.mkpath(file_info.absolutePath()))
        return true;

    if (error_message != nullptr)
        *error_message = QStringLiteral("Failed to create Copernicus provider cache directory: %1")
                             .arg(file_info.absolutePath());
    return false;
}

SourceLoadResult downloadSourceTile(const QString &provider_cache_directory,
                                    const CopernicusSourceAddress &address,
                                    bool allow_remote_fetch,
                                    QMutex *upstream_mutex,
                                    QSet<QNetworkReply *> *upstream_active_replies,
                                    quint64 *upstream_cancel_generation,
                                    quint64 request_cancel_generation,
                                    int connect_timeout_ms, int inactivity_timeout_ms,
                                    int download_deadline_ms,
                                    const QUrl &source_url = QUrl(),
                                    const std::shared_ptr<std::atomic_bool> &cancel_requested = {})
{
    SourceLoadResult result;
    const std::function<bool()> is_cancelled = [&]()
    {
        return cancel_requested && cancel_requested->load(std::memory_order_acquire);
    };
    if (is_cancelled())
    {
        result.status = SourceLoadStatus::Cancelled;
        result.error_message = QStringLiteral("Copernicus upstream download canceled");
        return result;
    }
    result.path = sourceTileCachePath(provider_cache_directory, address);

    const QFileInfo existing_info(result.path);
    if (existing_info.exists() && existing_info.isFile() && existing_info.isReadable() &&
        existing_info.size() > 0)
    {
        result.status = SourceLoadStatus::Ready;
        return result;
    }

    if (!allow_remote_fetch)
    {
        result.status = SourceLoadStatus::Unavailable;
        result.error_message = QStringLiteral(
            "Copernicus provider-native source tile is not cached and remote fetching is disabled: %1")
                                   .arg(result.path);
        return result;
    }

    if (!ensureParentDirectory(result.path, &result.error_message))
    {
        result.status = SourceLoadStatus::ReadError;
        return result;
    }

    QLockFile source_lock(result.path + QStringLiteral(".lock"));
    // A valid slow transfer can outlast the former fixed ten-minute stale-lock
    // threshold. Do not allow another process to consider its source lock stale
    // before the configured download deadline plus cleanup grace.
    const qint64 source_stale_lock_ms = std::max(
        qint64(ProviderSourceMinimumStaleLockMs),
        qint64(download_deadline_ms) + ProviderSourceLockGraceMs);
    source_lock.setStaleLockTime(int(std::min(
        source_stale_lock_ms, qint64(std::numeric_limits<int>::max()))));
    // Poll the cross-process source lock rather than blocking for up to three
    // minutes without noticing a shutdown/cancellation request. The lock still
    // protects the entire download and cache commit once acquired.
    QElapsedTimer lock_wait;
    lock_wait.start();
    bool source_locked = false;
    while (lock_wait.elapsed() < ProviderSourceLockTimeoutMs)
    {
        if (is_cancelled())
        {
            result.status = SourceLoadStatus::Cancelled;
            result.error_message = QStringLiteral("Copernicus upstream download canceled");
            return result;
        }
        if (upstream_mutex != nullptr && upstream_cancel_generation != nullptr)
        {
            QMutexLocker locker(upstream_mutex);
            if (*upstream_cancel_generation != request_cancel_generation)
            {
                result.status = SourceLoadStatus::Cancelled;
                result.error_message = QStringLiteral("Copernicus upstream download canceled");
                return result;
            }
        }

        const int remaining_ms = ProviderSourceLockTimeoutMs - int(lock_wait.elapsed());
        if (source_lock.tryLock(std::min(remaining_ms, 100)))
        {
            source_locked = true;
            break;
        }
    }
    if (!source_locked)
    {
        result.status = SourceLoadStatus::ReadError;
        result.error_message =
            QStringLiteral("Timed out waiting for Copernicus provider cache fill: %1")
                .arg(result.path);
        return result;
    }

    // Cancellation may have happened during the final lock attempt.
    if (is_cancelled())
    {
        result.status = SourceLoadStatus::Cancelled;
        result.error_message = QStringLiteral("Copernicus upstream download canceled");
        return result;
    }
    if (upstream_mutex != nullptr && upstream_cancel_generation != nullptr)
    {
        QMutexLocker locker(upstream_mutex);
        if (*upstream_cancel_generation != request_cancel_generation)
        {
            result.status = SourceLoadStatus::Cancelled;
            result.error_message = QStringLiteral("Copernicus upstream download canceled");
            return result;
        }
    }

    // Another normalized tile/process may have downloaded the same 1-degree COG while
    // this request waited for the source lock. Recheck before touching the network.
    const QFileInfo locked_existing_info(result.path);
    if (locked_existing_info.exists() && locked_existing_info.isFile() &&
        locked_existing_info.isReadable() && locked_existing_info.size() > 0)
    {
        result.status = SourceLoadStatus::Ready;
        return result;
    }

    // The incoming response is never the published cache entry. A retained
    // partial is usable only together with matching, atomically stored metadata.
    const QString partial_path = result.path + QStringLiteral(".partial");
    const QString metadata_path = result.path + QStringLiteral(".partial.meta");
    const QString incoming_path = result.path + QStringLiteral(".incoming");
    const std::optional<Internal::CopernicusPartialState> prior_state =
        Internal::loadCopernicusPartialState(partial_path, metadata_path,
                                             MaximumSourceDownloadBytes);
    if (!prior_state)
    {
        QFile::remove(partial_path);
        QFile::remove(metadata_path);
    }
    QFile::remove(incoming_path);
    const std::filesystem::path staging_directory(QFileInfo(incoming_path).absolutePath().toStdU16String());
    // Avoid initiating a native download when even a minimal write cannot fit.
    if (!reserveCacheDiskWrite(staging_directory, 1))
    {
        result.status = SourceLoadStatus::ReadError;
        result.error_message = QStringLiteral("Insufficient or unavailable cache disk space for Copernicus source");
        return result;
    }
    QFile output(incoming_path);
    if (!output.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Unbuffered))
    {
        result.status = SourceLoadStatus::ReadError;
        result.error_message = QStringLiteral("Failed to stage Copernicus source %1: %2")
                                   .arg(incoming_path, output.errorString());
        return result;
    }

    if (upstream_mutex != nullptr && upstream_cancel_generation != nullptr)
    {
        QMutexLocker locker(upstream_mutex);
        if (*upstream_cancel_generation != request_cancel_generation)
        {
            output.close();
            QFile::remove(incoming_path);
            result.status = SourceLoadStatus::Cancelled;
            result.error_message = QStringLiteral("Copernicus upstream download canceled");
            return result;
        }
    }

    if (is_cancelled())
    {
        output.close();
        QFile::remove(incoming_path);
        result.status = SourceLoadStatus::Cancelled;
        result.error_message = QStringLiteral("Copernicus upstream download canceled");
        return result;
    }
    QNetworkAccessManager network_manager;
    QNetworkRequest request(source_url.isEmpty() ? sourceTileUrl(address) : source_url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setTransferTimeout(inactivity_timeout_ms);
#ifdef Q_OS_WIN
    // Keep the Qt 6.7.0 Windows network path on HTTP/1.1 for the same reason
    // as raster tile fetching: avoid HTTP/2 replies that can remain unfinished
    // until the application-level timeout fires.
    request.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
#endif
    request.setRawHeader("User-Agent", "AOWIS-SERVER-MAP terrain-provider");
    if (prior_state)
    {
        request.setRawHeader("Range", "bytes=" +
            QByteArray::number(prior_state->downloaded_bytes) + "-");
        request.setRawHeader("If-Range", prior_state->strong_etag);
    }

    QNetworkReply *reply = network_manager.get(request);
    if (upstream_mutex != nullptr && upstream_active_replies != nullptr)
    {
        QMutexLocker locker(upstream_mutex);
        upstream_active_replies->insert(reply);
        if (upstream_cancel_generation != nullptr &&
            *upstream_cancel_generation != request_cancel_generation)
        {
            reply->abort();
        }
    }
    QEventLoop event_loop;
    // The token is owned by the single-flight job, not the provider. Poll on
    // the network worker event loop, so only this request is aborted.
    QTimer orphan_poll;
    if (cancel_requested)
    {
        QObject::connect(&orphan_poll, &QTimer::timeout, &event_loop,
                         [reply, cancel_requested]()
        {
            if (cancel_requested->load(std::memory_order_acquire) && !reply->isFinished())
                reply->abort();
        });
        orphan_poll.start(25);
        if (is_cancelled())
            reply->abort();
    }
    QTimer connection_deadline;
    connection_deadline.setSingleShot(true);
    bool connection_expired = false;
    QObject::connect(&connection_deadline, &QTimer::timeout, &event_loop,
                     [&connection_expired, reply]()
    {
        connection_expired = true;
        reply->abort();
    });
    QObject::connect(reply, &QNetworkReply::metaDataChanged, &connection_deadline,
                     &QTimer::stop);
    QObject::connect(reply, &QNetworkReply::downloadProgress, &connection_deadline,
                     &QTimer::stop);
    QTimer download_deadline;
    download_deadline.setSingleShot(true);
    bool deadline_expired = false;
    QObject::connect(&download_deadline, &QTimer::timeout, &event_loop,
                     [&deadline_expired, reply]()
    {
        deadline_expired = true;
        reply->abort();
    });
    bool write_failed = false;
    bool admission_denied = false;
    qint64 downloaded_bytes = 0;
    // Unknown/chunked HTTP lengths are safe too. Reserve each incoming chunk,
    // hold through its unbuffered write and flush, then let the next space
    // query account for the bytes already written. No whole-file RAM buffer.
    const std::function<bool(const QByteArray &)> stage_bytes =
        [&output, &staging_directory, &admission_denied](const QByteArray &data)
    {
        if (data.isEmpty()) return true;
        const CacheDiskWriteReservation reservation = reserveCacheDiskWrite(
            staging_directory, std::uint64_t(data.size()));
        if (!reservation)
        {
            admission_denied = true;
            return false;
        }
        return output.write(data) == data.size() && output.flush();
    };

    QObject::connect(reply, &QNetworkReply::readyRead, &event_loop, [reply,
                                                                 &write_failed,
                                                                 &downloaded_bytes,
                                                                 &stage_bytes]()
    {
        // An abort can close the QIODevice before a queued read is handled.
        if (!reply->isReadable())
            return;
        if (write_failed)
        {
            reply->readAll();
            return;
        }

        const QByteArray data = reply->readAll();
        downloaded_bytes += data.size();
        if (downloaded_bytes > MaximumSourceDownloadBytes || !stage_bytes(data))
        {
            write_failed = true;
            reply->abort();
        }
    });
    QObject::connect(reply, &QNetworkReply::finished, &event_loop, &QEventLoop::quit);
    connection_deadline.start(connect_timeout_ms);
    download_deadline.start(download_deadline_ms);
    if (!reply->isFinished())
        event_loop.exec();
    connection_deadline.stop();
    download_deadline.stop();
    orphan_poll.stop();

    bool canceled = is_cancelled();
    if (upstream_mutex != nullptr)
    {
        QMutexLocker locker(upstream_mutex);
        if (upstream_active_replies != nullptr)
            upstream_active_replies->remove(reply);
        canceled = canceled || (upstream_cancel_generation != nullptr &&
            *upstream_cancel_generation != request_cancel_generation);
    }

    // Finished does not imply readable: aborted replies may be closed.
    if (!write_failed && reply->isReadable())
    {
        const QByteArray trailing = reply->readAll();
        downloaded_bytes += trailing.size();
        if (downloaded_bytes > MaximumSourceDownloadBytes || !stage_bytes(trailing))
            write_failed = true;
    }

    const int http_status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QVariant content_length_header = reply->header(QNetworkRequest::ContentLengthHeader);
    bool valid_content_length = false;
    const qint64 content_length = content_length_header.toLongLong(&valid_content_length);
    const QByteArray etag = reply->rawHeader("ETag");
    const QByteArray content_range = reply->rawHeader("Content-Range");
    const QNetworkReply::NetworkError network_error = reply->error();
    const QString network_error_text = reply->errorString();
    const QUrl request_url = reply->url();
    reply->deleteLater();
    output.close();

    const std::function<void()> discard_incoming = [&]() { QFile::remove(incoming_path); };
    const std::function<void()> discard_partial = [&]()
    {
        QFile::remove(partial_path);
        QFile::remove(metadata_path);
    };
    if (canceled)
    {
        discard_incoming();
        result.status = SourceLoadStatus::Cancelled;
        result.error_message = QStringLiteral("Copernicus upstream download canceled");
        return result;
    }
    if (write_failed)
    {
        discard_incoming();
        result.status = SourceLoadStatus::ReadError;
        result.error_message = admission_denied
            ? QStringLiteral("Insufficient or unavailable cache disk space for Copernicus source: %1").arg(incoming_path)
            : downloaded_bytes > MaximumSourceDownloadBytes
            ? QStringLiteral("Copernicus source tile exceeded the %1 MiB safety limit: %2")
                  .arg(MaximumSourceDownloadBytes / (1024LL * 1024LL))
                  .arg(request_url.toString())
            : QStringLiteral("Failed to stage Copernicus provider source: %1").arg(incoming_path);
        return result;
    }
    if (http_status == 404 || network_error == QNetworkReply::ContentNotFoundError)
    {
        discard_incoming();
        discard_partial();
        result.status = SourceLoadStatus::Unavailable;
        result.source_confirmed_unavailable = true;
        result.error_message = QStringLiteral("Copernicus GLO-30 source tile is unavailable: %1")
                                   .arg(request_url.toString());
        return result;
    }

    // Some Qt/network backends can finish a reply without a NetworkError when
    // the peer closes after fewer bytes than its declared Content-Length.
    // Treat that as an interrupted transfer too: verified 200/206 prefixes
    // remain resumable, while incomplete data is never published as a GeoTIFF.
    const bool truncated_response =
        (http_status == 200 || http_status == 206) && valid_content_length &&
        content_length > 0 && downloaded_bytes < content_length;

    // Preserve a failed full response only when the server identifies an
    // immutable entity and the expected size. Interrupted resumptions leave
    // their previously validated prefix untouched.
    if (network_error != QNetworkReply::NoError || connection_expired ||
        deadline_expired || truncated_response)
    {
        if (http_status == 200 && downloaded_bytes > 0 &&
            valid_content_length && content_length > downloaded_bytes &&
            content_length <= MaximumSourceDownloadBytes &&
            Internal::validCopernicusStrongEtag(etag))
        {
            discard_partial();
            if (QFile::rename(incoming_path, partial_path))
            {
                const Internal::CopernicusPartialState state{downloaded_bytes,
                                                              content_length, etag};
                if (!Internal::saveCopernicusPartialState(metadata_path, state,
                                                          MaximumSourceDownloadBytes))
                    discard_partial();
            }
            else
                discard_incoming();
        }
        else if (http_status == 206 && prior_state && downloaded_bytes > 0)
        {
            const std::optional<Internal::CopernicusContentRange> range =
                Internal::parseCopernicusContentRange(content_range);
            const qint64 remaining = prior_state->total_bytes - prior_state->downloaded_bytes;
            if (range && range->first == prior_state->downloaded_bytes &&
                range->total == prior_state->total_bytes &&
                range->last + 1 == range->total &&
                range->last - range->first + 1 == remaining &&
                etag == prior_state->strong_etag &&
                valid_content_length && content_length == remaining &&
                downloaded_bytes < remaining)
            {
                Internal::appendCopernicusPartialSuffix(
                    partial_path, metadata_path, incoming_path, *prior_state,
                    downloaded_bytes, MaximumSourceDownloadBytes);
            }
            discard_incoming();
        }
        else
            discard_incoming();
        result.status = SourceLoadStatus::NetworkError;
        result.error_message = QStringLiteral("Copernicus transfer interrupted: %1 (%2)")
                                   .arg(request_url.toString(), network_error_text);
        return result;
    }

    if (http_status != 200 && http_status != 206)
    {
        discard_incoming();
        if (http_status == 416)
            discard_partial();
        result.status = SourceLoadStatus::NetworkError;
        result.error_message = QStringLiteral("Copernicus upstream rejected request: HTTP %1, %2")
                                   .arg(http_status).arg(request_url.toString());
        return result;
    }

    bool append_prior = false;
    if (http_status == 206 && prior_state)
    {
        append_prior = Internal::classifyCopernicusResumeResponse(
            http_status, prior_state->downloaded_bytes, downloaded_bytes,
            content_range, prior_state->strong_etag, etag,
            MaximumSourceDownloadBytes) == Internal::CopernicusResumeAction::AppendVerifiedRange;
        if (append_prior && prior_state->downloaded_bytes + downloaded_bytes !=
                prior_state->total_bytes)
            append_prior = false;
    }
    const bool complete_full = Internal::completeCopernicusResponse(
        http_status, downloaded_bytes, valid_content_length ? content_length : -1);
    if ((!append_prior && !complete_full) ||
        (append_prior && valid_content_length && content_length != downloaded_bytes))
    {
        discard_incoming();
        if (http_status == 206)
            discard_partial();
        result.status = SourceLoadStatus::NetworkError;
        result.error_message = QStringLiteral("Copernicus returned incomplete or inconsistent source bytes: %1")
                                   .arg(request_url.toString());
        return result;
    }

    if (is_cancelled())
    {
        discard_incoming();
        result.status = SourceLoadStatus::Cancelled;
        result.error_message = QStringLiteral("Copernicus upstream download canceled");
        return result;
    }

    // Publish only after the entire response (and optional verified prefix)
    // has been copied into QSaveFile. A failed commit leaves the old cache
    // entry untouched. Copy in chunks to avoid allocating a whole GeoTIFF.
    if (!Internal::publishCopernicusSource(result.path, incoming_path,
                                            append_prior ? partial_path : QString()))
    {
        discard_incoming();
        result.status = SourceLoadStatus::ReadError;
        result.error_message = QStringLiteral("Failed to publish complete Copernicus source: %1")
                                   .arg(result.path);
        return result;
    }
    discard_incoming();
    discard_partial();
    result.status = SourceLoadStatus::Ready;
    result.downloaded = true;
    result.error_message.clear();
    return result;
}

// libtiff exposes GeoTIFF tags (unknown to it without libgeotiff) as
// anonymous fields. Their count argument is uint32 or uint16 depending on the
// field definition, so ask libtiff instead of assuming either.
template <typename Value>
bool readTiffArrayTag(TIFF *tiff, uint32_t tag, TIFFDataType type,
                      const Value **values, uint32_t *count)
{
    const TIFFField *field = TIFFFindField(tiff, tag, TIFF_ANY);
    if (field == nullptr || TIFFFieldDataType(field) != type || TIFFFieldPassCount(field) == 0)
        return false;

    void *data = nullptr;
    if (TIFFFieldReadCount(field) == TIFF_VARIABLE2)
    {
        uint32_t value_count = 0;
        if (TIFFGetField(tiff, tag, &value_count, &data) != 1)
            return false;
        *count = value_count;
    }
    else
    {
        uint16_t value_count = 0;
        if (TIFFGetField(tiff, tag, &value_count, &data) != 1)
            return false;
        *count = value_count;
    }
    *values = static_cast<const Value *>(data);
    return data != nullptr;
}

class CopernicusRaster
{
public:
    CopernicusRaster(const QString &path, const CopernicusSourceAddress &address)
        : path(path),
          address(address)
    {
    }

    ~CopernicusRaster()
    {
        if (this->tiff != nullptr)
            TIFFClose(this->tiff);
    }

    bool open(QString *error_message)
    {
        const QByteArray encoded_path = QFile::encodeName(this->path);
        this->tiff = TIFFOpen(encoded_path.constData(), "r");
        if (this->tiff == nullptr)
        {
            if (error_message != nullptr)
                *error_message = QStringLiteral("Failed to open Copernicus GeoTIFF: %1").arg(this->path);
            return false;
        }

        uint16_t bits_per_sample = 0;
        uint16_t samples_per_pixel = 1;
        uint16_t sample_format = SAMPLEFORMAT_UINT;
        uint16_t planar_config = PLANARCONFIG_CONTIG;
        if (TIFFGetField(this->tiff, TIFFTAG_IMAGEWIDTH, &this->width) != 1 ||
            TIFFGetField(this->tiff, TIFFTAG_IMAGELENGTH, &this->height) != 1 ||
            TIFFGetFieldDefaulted(this->tiff, TIFFTAG_BITSPERSAMPLE, &bits_per_sample) != 1 ||
            TIFFGetFieldDefaulted(this->tiff, TIFFTAG_SAMPLESPERPIXEL, &samples_per_pixel) != 1 ||
            TIFFGetFieldDefaulted(this->tiff, TIFFTAG_SAMPLEFORMAT, &sample_format) != 1 ||
            TIFFGetFieldDefaulted(this->tiff, TIFFTAG_PLANARCONFIG, &planar_config) != 1)
        {
            if (error_message != nullptr)
                *error_message = QStringLiteral("Copernicus GeoTIFF is missing required raster metadata: %1")
                                     .arg(this->path);
            return false;
        }

        if (this->width == 0 || this->height == 0 || bits_per_sample != 32 ||
            samples_per_pixel != 1 || sample_format != SAMPLEFORMAT_IEEEFP ||
            planar_config != PLANARCONFIG_CONTIG)
        {
            if (error_message != nullptr)
            {
                *error_message = QStringLiteral(
                    "Unsupported Copernicus GeoTIFF layout in %1 (width=%2 height=%3 bits=%4 samples=%5 format=%6 planar=%7)")
                                     .arg(this->path)
                                     .arg(this->width)
                                     .arg(this->height)
                                     .arg(bits_per_sample)
                                     .arg(samples_per_pixel)
                                     .arg(sample_format)
                                     .arg(planar_config);
            }
            return false;
        }

        this->tiled = TIFFIsTiled(this->tiff) != 0;
        if (this->tiled)
        {
            if (TIFFGetField(this->tiff, TIFFTAG_TILEWIDTH, &this->tile_width) != 1 ||
                TIFFGetField(this->tiff, TIFFTAG_TILELENGTH, &this->tile_height) != 1 ||
                this->tile_width == 0 || this->tile_height == 0)
            {
                if (error_message != nullptr)
                    *error_message = QStringLiteral("Copernicus tiled GeoTIFF has invalid tile geometry: %1")
                                         .arg(this->path);
                return false;
            }
        }
        else
        {
            if (TIFFGetFieldDefaulted(this->tiff, TIFFTAG_ROWSPERSTRIP,
                                      &this->rows_per_strip) != 1 ||
                this->rows_per_strip == 0)
            {
                if (error_message != nullptr)
                    *error_message = QStringLiteral("Copernicus stripped GeoTIFF has invalid strip geometry: %1")
                                         .arg(this->path);
                return false;
            }
        }

        return validateGeoreferencing(error_message);
    }

    int pixelWidth() const
    {
        return int(this->width);
    }

    int pixelHeight() const
    {
        return int(this->height);
    }

    std::optional<float> pixel(int column, int row, QString *error_message)
    {
        if (column < 0 || row < 0 || column >= int(this->width) || row >= int(this->height))
            return std::nullopt;

        if (this->tiled)
            return tiledPixel(column, row, error_message);
        return strippedPixel(column, row, error_message);
    }

    // Visits the window [column_first, column_last] x [row_first, row_last]
    // (inclusive, inside the raster) as contiguous runs of one row, block by
    // block, so each compressed block is decoded once no matter how many
    // output samples read it. Values the point samplers reject as no-data are
    // NaN in a run. Returns false (with a message) on a decode failure.
    using RowRunVisitor = std::function<void(int row, int column, const float *values, int count)>;
    bool visitWindow(int column_first, int column_last, int row_first, int row_last,
                     const RowRunVisitor &visitor, QString *error_message)
    {
        if (column_first < 0 || row_first < 0 || column_last >= int(this->width) ||
            row_last >= int(this->height) || column_first > column_last || row_first > row_last)
            return true;
        std::vector<float> run;
        if (this->tiled)
        {
            const int tile_width = int(this->tile_width);
            const int tile_height = int(this->tile_height);
            for (int tile_y = row_first / tile_height * tile_height; tile_y <= row_last;
                 tile_y += tile_height)
            {
                for (int tile_x = column_first / tile_width * tile_width; tile_x <= column_last;
                     tile_x += tile_width)
                {
                    const ttile_t tile_index =
                        TIFFComputeTile(this->tiff, uint32_t(tile_x), uint32_t(tile_y), 0, 0);
                    QByteArray uncached_block;
                    const QByteArray *block = tileBlock(tile_index, &uncached_block, error_message);
                    if (block == nullptr)
                        return false;
                    const int first_column = std::max(column_first, tile_x);
                    const int last_column = std::min(column_last, tile_x + tile_width - 1);
                    const int last_row = std::min(row_last, tile_y + tile_height - 1);
                    for (int row = std::max(row_first, tile_y); row <= last_row; ++row)
                    {
                        const qsizetype byte_offset =
                            (qsizetype(row - tile_y) * qsizetype(tile_width) +
                             qsizetype(first_column - tile_x)) * qsizetype(sizeof(float));
                        if (!copyRun(*block, byte_offset, last_column - first_column + 1,
                                     &run, error_message))
                            return false;
                        visitor(row, first_column, run.data(), int(run.size()));
                    }
                }
            }
            return true;
        }
        for (int row = row_first; row <= row_last; ++row)
        {
            const tstrip_t strip_index = TIFFComputeStrip(this->tiff, uint32_t(row), 0);
            QByteArray uncached_block;
            const QByteArray *block = stripBlock(strip_index, &uncached_block, error_message);
            if (block == nullptr)
                return false;
            const qsizetype byte_offset =
                (qsizetype(row % int(this->rows_per_strip)) * qsizetype(this->width) +
                 qsizetype(column_first)) * qsizetype(sizeof(float));
            if (!copyRun(*block, byte_offset, column_last - column_first + 1, &run, error_message))
                return false;
            visitor(row, column_first, run.data(), int(run.size()));
        }
        return true;
    }

private:
    // The samplers assume the GLO-30 grid: RasterPixelIsPoint, the centre of
    // pixel (0,0) on the cell's north-west corner, exactly width x height
    // pixels per degree. Rasters carrying GeoTIFF georeferencing must agree,
    // so a reprocessed upstream product fails loudly instead of shifting
    // elevations. Rasters without any georeferencing tags are accepted.
    bool validateGeoreferencing(QString *error_message) const
    {
        const double *scale = nullptr;
        uint32_t scale_count = 0;
        const double *tiepoint = nullptr;
        uint32_t tiepoint_count = 0;
        const bool has_scale = readTiffArrayTag(
            this->tiff, GeoTiffModelPixelScaleTag, TIFF_DOUBLE, &scale, &scale_count);
        const bool has_tiepoint = readTiffArrayTag(
            this->tiff, GeoTiffModelTiepointTag, TIFF_DOUBLE, &tiepoint, &tiepoint_count);
        if (!has_scale && !has_tiepoint)
            return true;

        if (!has_scale || !has_tiepoint || scale_count < 2 || tiepoint_count < 6)
        {
            if (error_message != nullptr)
                *error_message = QStringLiteral(
                    "Copernicus GeoTIFF has incomplete georeferencing tags: %1").arg(this->path);
            return false;
        }

        // GeoTIFF defaults to PixelIsArea when the raster type key is absent.
        uint16_t raster_type = GeoTiffRasterPixelIsArea;
        const uint16_t *keys = nullptr;
        uint32_t key_count = 0;
        if (readTiffArrayTag(this->tiff, GeoTiffGeoKeyDirectoryTag, TIFF_SHORT, &keys, &key_count) &&
            key_count >= 4)
        {
            const uint32_t entries = keys[3];
            for (uint32_t entry = 0; entry < entries && 4 + entry * 4 + 3 < key_count; ++entry)
            {
                const uint32_t offset = 4 + entry * 4;
                // Location 0: the value is stored inline in the directory.
                if (keys[offset] == GeoTiffRasterTypeGeoKey && keys[offset + 1] == 0)
                    raster_type = keys[offset + 3];
            }
        }

        const double pixel_width_deg = scale[0];
        const double pixel_height_deg = scale[1];
        // Raster coordinate of pixel (0,0)'s centre: 0.5 for PixelIsArea, 0 for PixelIsPoint.
        const double centre_offset = raster_type == GeoTiffRasterPixelIsArea ? 0.5 : 0.0;
        const double first_centre_longitude =
            tiepoint[3] + (centre_offset - tiepoint[0]) * pixel_width_deg;
        const double first_centre_latitude =
            tiepoint[4] - (centre_offset - tiepoint[1]) * pixel_height_deg;
        const double expected_longitude = double(this->address.west_deg);
        const double expected_latitude = double(this->address.south_deg + 1);
        const bool consistent =
            (raster_type == GeoTiffRasterPixelIsArea || raster_type == GeoTiffRasterPixelIsPoint) &&
            std::isfinite(pixel_width_deg) && std::isfinite(pixel_height_deg) &&
            pixel_width_deg > 0.0 && pixel_height_deg > 0.0 &&
            std::isfinite(first_centre_longitude) && std::isfinite(first_centre_latitude) &&
            std::abs(pixel_width_deg * double(this->width) - 1.0) <= 1e-6 &&
            std::abs(pixel_height_deg * double(this->height) - 1.0) <= 1e-6 &&
            std::abs(first_centre_longitude - expected_longitude) * double(this->width) <= 0.01 &&
            std::abs(first_centre_latitude - expected_latitude) * double(this->height) <= 0.01;
        if (consistent)
            return true;

        if (error_message != nullptr)
        {
            *error_message = QStringLiteral(
                "Copernicus GeoTIFF georeferencing does not match the GLO-30 cell grid "
                "(raster type %1, first pixel centre %2,%3, expected %4,%5, pixel size %6 x %7 deg): %8")
                                 .arg(int(raster_type))
                                 .arg(first_centre_longitude, 0, 'g', 12)
                                 .arg(first_centre_latitude, 0, 'g', 12)
                                 .arg(expected_longitude)
                                 .arg(expected_latitude)
                                 .arg(pixel_width_deg, 0, 'g', 12)
                                 .arg(pixel_height_deg, 0, 'g', 12)
                                 .arg(this->path);
        }
        return false;
    }

    // Decoded block from the per-raster cache, decoding it on a miss. When the
    // cache refuses the block (budget), it is returned in *uncached_block.
    const QByteArray *tileBlock(ttile_t tile_index, QByteArray *uncached_block,
                                QString *error_message)
    {
        const quint32 cache_key = quint32(tile_index);
        const QByteArray *block = this->decoded_blocks.find(cache_key);
        if (block != nullptr)
            return block;

        const tmsize_t tile_bytes = TIFFTileSize(this->tiff);
        if (tile_bytes <= 0 || tile_bytes > MaximumDecodedRasterBlockCacheBytes)
        {
            if (error_message != nullptr)
                *error_message = QStringLiteral("Copernicus GeoTIFF tile buffer size is invalid: %1")
                                     .arg(this->path);
            return nullptr;
        }

        Internal::CopernicusTemporaryDecodeReservation decode_reservation(
            Internal::sharedCopernicusTemporaryDecodeBudget(), qsizetype(tile_bytes));
        if (!decode_reservation.acquired())
        {
            if (error_message != nullptr)
                *error_message = QStringLiteral(
                    "Copernicus temporary TIFF decode memory budget exhausted: %1")
                                     .arg(this->path);
            return nullptr;
        }
        QByteArray decoded(int(tile_bytes), '\0');
        if (TIFFReadEncodedTile(this->tiff, tile_index, decoded.data(), tile_bytes) < 0)
        {
            if (error_message != nullptr)
                *error_message = QStringLiteral("Failed to decode Copernicus GeoTIFF tile block: %1")
                                     .arg(this->path);
            return nullptr;
        }
        if (this->decoded_blocks.insert(cache_key, decoded))
            return this->decoded_blocks.find(cache_key);
        *uncached_block = std::move(decoded);
        return uncached_block;
    }

    const QByteArray *stripBlock(tstrip_t strip_index, QByteArray *uncached_block,
                                 QString *error_message)
    {
        const quint32 cache_key = quint32(strip_index);
        const QByteArray *block = this->decoded_blocks.find(cache_key);
        if (block != nullptr)
            return block;

        const tmsize_t strip_bytes = TIFFStripSize(this->tiff);
        if (strip_bytes <= 0 || strip_bytes > MaximumDecodedRasterBlockCacheBytes)
        {
            if (error_message != nullptr)
                *error_message = QStringLiteral("Copernicus GeoTIFF strip buffer size is invalid: %1")
                                     .arg(this->path);
            return nullptr;
        }

        Internal::CopernicusTemporaryDecodeReservation decode_reservation(
            Internal::sharedCopernicusTemporaryDecodeBudget(), qsizetype(strip_bytes));
        if (!decode_reservation.acquired())
        {
            if (error_message != nullptr)
                *error_message = QStringLiteral(
                    "Copernicus temporary TIFF decode memory budget exhausted: %1")
                                     .arg(this->path);
            return nullptr;
        }
        QByteArray decoded(int(strip_bytes), '\0');
        if (TIFFReadEncodedStrip(this->tiff, strip_index, decoded.data(), strip_bytes) < 0)
        {
            if (error_message != nullptr)
                *error_message = QStringLiteral("Failed to decode Copernicus GeoTIFF strip: %1")
                                     .arg(this->path);
            return nullptr;
        }
        if (this->decoded_blocks.insert(cache_key, decoded))
            return this->decoded_blocks.find(cache_key);
        *uncached_block = std::move(decoded);
        return uncached_block;
    }

    std::optional<float> tiledPixel(int column, int row, QString *error_message)
    {
        const uint32_t tile_x = uint32_t(column) / this->tile_width * this->tile_width;
        const uint32_t tile_y = uint32_t(row) / this->tile_height * this->tile_height;
        const ttile_t tile_index = TIFFComputeTile(this->tiff, tile_x, tile_y, 0, 0);
        QByteArray uncached_block;
        const QByteArray *block = tileBlock(tile_index, &uncached_block, error_message);
        if (block == nullptr)
            return std::nullopt;

        const int local_column = column - int(tile_x);
        const int local_row = row - int(tile_y);
        const qsizetype byte_offset =
            (qsizetype(local_row) * qsizetype(this->tile_width) + qsizetype(local_column)) *
            qsizetype(sizeof(float));
        return floatAt(*block, byte_offset, error_message);
    }

    std::optional<float> strippedPixel(int column, int row, QString *error_message)
    {
        const tstrip_t strip_index = TIFFComputeStrip(this->tiff, uint32_t(row), 0);
        QByteArray uncached_block;
        const QByteArray *block = stripBlock(strip_index, &uncached_block, error_message);
        if (block == nullptr)
            return std::nullopt;

        const int local_row = row % int(this->rows_per_strip);
        const qsizetype byte_offset =
            (qsizetype(local_row) * qsizetype(this->width) + qsizetype(column)) *
            qsizetype(sizeof(float));
        return floatAt(*block, byte_offset, error_message);
    }

    // The same no-data rule as floatAt(), applied to a contiguous run.
    static bool validElevation(float value)
    {
        return std::isfinite(value) && value > -10000.0f && value < 100000.0f;
    }

    bool copyRun(const QByteArray &decoded, qsizetype byte_offset, int count,
                 std::vector<float> *run, QString *error_message) const
    {
        // Validate the range without overflowing either the byte count or
        // the end offset, including on platforms with 32-bit qsizetype.
        if (count <= 0 || byte_offset < 0 || byte_offset > decoded.size() ||
            qsizetype(count) > (decoded.size() - byte_offset) / qsizetype(sizeof(float)))
        {
            if (error_message != nullptr)
                *error_message = QStringLiteral("Copernicus GeoTIFF decoded block is shorter than expected: %1")
                                     .arg(this->path);
            return false;
        }
        const qsizetype bytes = qsizetype(count) * qsizetype(sizeof(float));
        run->resize(std::size_t(count));
        // memcpy: QByteArray storage carries no float alignment guarantee.
        // GCC may diagnose the shared empty QByteArray::_empty (one byte)
        // after inlining into visitWindow()/fetchTile(), as either
        // -Wstringop-overread or -Warray-bounds. The range check above proves
        // that at least one complete float is present, so the empty-array
        // path cannot reach this call. Suppress only these diagnostics here.
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 11
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstringop-overread"
#pragma GCC diagnostic ignored "-Warray-bounds"
#endif
        std::memcpy(run->data(), decoded.constData() + byte_offset, std::size_t(bytes));
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 11
#pragma GCC diagnostic pop
#endif
        for (float &value : *run)
        {
            if (!validElevation(value))
                value = std::numeric_limits<float>::quiet_NaN();
        }
        return true;
    }

    std::optional<float> floatAt(const QByteArray &decoded, qsizetype byte_offset,
                                 QString *error_message) const
    {
        if (byte_offset < 0 || byte_offset + qsizetype(sizeof(float)) > decoded.size())
        {
            if (error_message != nullptr)
                *error_message = QStringLiteral("Copernicus GeoTIFF decoded block is shorter than expected: %1")
                                     .arg(this->path);
            return std::nullopt;
        }

        float value = 0.0f;
        std::memcpy(&value, decoded.constData() + byte_offset, sizeof(float));
        if (!validElevation(value))
            return std::nullopt;
        return value;
    }

    QString path;
    CopernicusSourceAddress address;
    TIFF *tiff = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t tile_width = 0;
    uint32_t tile_height = 0;
    uint32_t rows_per_strip = 0;
    bool tiled = false;
    Internal::CopernicusDecodedBlockCache decoded_blocks{
        MaximumDecodedRasterBlockCacheBytes, &Internal::sharedCopernicusDecodedBlockBudget()};
};

class CopernicusRasterSet
{
public:
    CopernicusRasterSet(const QString &provider_cache_directory, bool allow_remote_fetch,
                        QHash<QString, QDateTime> *unavailable_source_until,
                        QMutex *unavailable_source_mutex, QMutex *upstream_mutex,
                        QSet<QNetworkReply *> *upstream_active_replies,
                        quint64 *upstream_cancel_generation, quint64 request_cancel_generation,
                        int connect_timeout_ms, int inactivity_timeout_ms,
                        int download_deadline_ms)
        : provider_cache_directory(provider_cache_directory),
          allow_remote_fetch(allow_remote_fetch),
          unavailable_source_until(unavailable_source_until),
          unavailable_source_mutex(unavailable_source_mutex),
          upstream_mutex(upstream_mutex),
          upstream_active_replies(upstream_active_replies),
          upstream_cancel_generation(upstream_cancel_generation),
          request_cancel_generation(request_cancel_generation),
          connect_timeout_ms(connect_timeout_ms),
          inactivity_timeout_ms(inactivity_timeout_ms),
          download_deadline_ms(download_deadline_ms)
    {
    }

    std::optional<float> sample(double latitude_deg, double longitude_deg)
    {
        if (this->fatal_status.has_value())
            return std::nullopt;

        const CopernicusSourceAddress base_address =
            sourceAddressForCoordinate(latitude_deg, longitude_deg);
        CopernicusRaster *base_raster = raster(base_address);
        if (base_raster == nullptr)
            return std::nullopt;

        const double pixel_x =
            (longitude_deg - double(base_address.west_deg)) * double(base_raster->pixelWidth());
        const double north_deg = double(base_address.south_deg + 1);
        const double pixel_y =
            (north_deg - latitude_deg) * double(base_raster->pixelHeight());

        const int column0 = std::max(0, int(std::floor(pixel_x)));
        const int row0 = std::max(0, int(std::floor(pixel_y)));
        const int column1 = column0 + 1;
        const int row1 = row0 + 1;
        const double column_fraction = std::clamp(pixel_x - double(column0), 0.0, 1.0);
        const double row_fraction = std::clamp(pixel_y - double(row0), 0.0, 1.0);
        const double weights[4] = {
            (1.0 - column_fraction) * (1.0 - row_fraction),
            column_fraction * (1.0 - row_fraction),
            (1.0 - column_fraction) * row_fraction,
            column_fraction * row_fraction
        };
        const int columns[4] = { column0, column1, column0, column1 };
        const int rows[4] = { row0, row0, row1, row1 };

        double weighted_value = 0.0;
        for (int index = 0; index < 4; ++index)
        {
            if (weights[index] <= std::numeric_limits<double>::epsilon())
                continue;

            const std::optional<float> value = sourceGridValue(
                base_address, base_raster->pixelWidth(), base_raster->pixelHeight(),
                columns[index], rows[index]);
            if (!value.has_value())
                return std::nullopt;
            weighted_value += weights[index] * double(value.value());
        }

        if (!std::isfinite(weighted_value))
            return std::nullopt;
        return float(weighted_value);
    }

    // Sample the original GeoTIFF pixel whose footprint contains this
    // coordinate, without bilinear interpolation. Conditioning/storage
    // analyses must not operate on elevations interpolated by the renderer's
    // terrain normalization. GLO-30 is RasterPixelIsPoint: pixel centres lie
    // on whole multiples of the spacing from the cell's north-west corner, so
    // the containing pixel is the nearest centre. In the last half pixel of a
    // cell that is the first pixel of the east or south neighbour cell.
    std::optional<float> sampleNative(double latitude_deg, double longitude_deg)
    {
        if (this->fatal_status.has_value())
            return std::nullopt;
        const CopernicusSourceAddress address =
            sourceAddressForCoordinate(latitude_deg, longitude_deg);
        CopernicusRaster *source_raster = raster(address);
        if (source_raster == nullptr)
            return std::nullopt;
        const int column = int(std::llround(
            (longitude_deg - double(address.west_deg)) * double(source_raster->pixelWidth())));
        const int row = int(std::llround(
            (double(address.south_deg + 1) - latitude_deg) * double(source_raster->pixelHeight())));
        return sourceGridValue(address, source_raster->pixelWidth(), source_raster->pixelHeight(),
                               std::max(0, column), std::max(0, row));
    }

    // Source pixel size (degrees) of the cell containing the coordinate;
    // false when that cell has no source.
    bool pixelSizeAt(double latitude_deg, double longitude_deg,
                     double *pixel_width_deg, double *pixel_height_deg)
    {
        if (this->fatal_status.has_value())
            return false;
        CopernicusRaster *source_raster =
            raster(sourceAddressForCoordinate(latitude_deg, longitude_deg));
        if (source_raster == nullptr)
            return false;
        *pixel_width_deg = 1.0 / double(source_raster->pixelWidth());
        *pixel_height_deg = 1.0 / double(source_raster->pixelHeight());
        return true;
    }

    // Area-weighted accumulation of every source pixel over a grid of sample
    // boxes. Box (row i, column j) spans longitudes [longitude_edges[j],
    // longitude_edges[j + 1]] and latitudes [latitude_edges[i + 1],
    // latitude_edges[i]]; longitude edges ascend and may pass +-180 deg (the
    // antimeridian is wrapped), latitude edges descend. A pixel's footprint is
    // its RasterPixelIsPoint centre +- half a pixel; its weight in a box is
    // the overlap area in square degrees. sums/weights are row-major
    // (rows x columns) and receive weight * elevation and weight; no-data
    // pixels and missing source cells contribute nothing. Every source pixel
    // is read once, block by block. False only on a fatal source failure.
    bool accumulateAreaAverages(const std::vector<double> &longitude_edges,
                                const std::vector<double> &latitude_edges,
                                std::vector<double> *sums, std::vector<double> *weights,
                                TerrainSourceStatistics *statistics)
    {
        const int columns = int(longitude_edges.size()) - 1;
        const int rows = int(latitude_edges.size()) - 1;
        *statistics = TerrainSourceStatistics{};
        sums->assign(std::size_t(rows) * std::size_t(columns), 0.0);
        weights->assign(std::size_t(rows) * std::size_t(columns), 0.0);
        const double west = longitude_edges.front();
        const double east = longitude_edges.back();
        const double north = latitude_edges.front();
        const double south = latitude_edges.back();

        // Candidate cells: a cell (south s, west w) has pixel footprints in
        // longitude [w - half, w + 1 - half) and latitude (s + half, s + 1 +
        // half]. The bounds are conservative; empty pixel ranges are skipped.
        // normalizedTileSourceAddresses() lists a superset of these cells.
        const int first_south = std::max(-90, int(std::floor(south - MaximumSourceHalfPixelLatitudeDeg)));
        const int last_south = std::min(89, int(std::ceil(north - MaximumSourceHalfPixelLatitudeDeg)) - 1);
        const int first_west = int(std::floor(west));
        const int last_west = int(std::floor(east + MaximumSourceHalfPixelLongitudeDeg));

        // Per pixel column / row: the boxes it overlaps and by how much.
        struct Overlap
        {
            int sample = 0;
            double weight = 0.0;
        };
        std::vector<int> column_begin;
        std::vector<Overlap> column_overlaps;
        std::vector<int> row_begin;
        std::vector<Overlap> row_overlaps;
        std::vector<double> row_sums(std::size_t(columns), 0.0);
        std::vector<double> row_weights(std::size_t(columns), 0.0);

        for (int cell_south = first_south; cell_south <= last_south; ++cell_south)
        {
            for (int unwrapped_west = first_west; unwrapped_west <= last_west; ++unwrapped_west)
            {
                CopernicusSourceAddress address;
                address.south_deg = cell_south;
                address.west_deg = wrappedSourceWest(unwrapped_west);
                CopernicusRaster *source_raster = raster(address);
                if (this->fatal_status.has_value())
                    return false;
                if (source_raster == nullptr)
                {
                    ++statistics->missing_source_cells;
                    continue;
                }
                const int pixel_columns = source_raster->pixelWidth();
                const int pixel_rows = source_raster->pixelHeight();
                const double cell_west = double(unwrapped_west);
                const double cell_north = double(cell_south + 1);

                // Pixels whose footprint overlaps the window with positive area.
                const int column_first = std::max(
                    0, int(std::floor((west - cell_west) * pixel_columns - 0.5)) + 1);
                const int column_last = std::min(
                    pixel_columns - 1, int(std::ceil((east - cell_west) * pixel_columns + 0.5)) - 1);
                const int row_first = std::max(
                    0, int(std::floor((cell_north - north) * pixel_rows - 0.5)) + 1);
                const int row_last = std::min(
                    pixel_rows - 1, int(std::ceil((cell_north - south) * pixel_rows + 0.5)) - 1);
                if (column_first > column_last || row_first > row_last)
                    continue;

                column_begin.assign(std::size_t(column_last - column_first + 2), 0);
                column_overlaps.clear();
                for (int column = column_first; column <= column_last; ++column)
                {
                    column_begin[std::size_t(column - column_first)] = int(column_overlaps.size());
                    const double low = cell_west + (double(column) - 0.5) / pixel_columns;
                    const double high = cell_west + (double(column) + 0.5) / pixel_columns;
                    int sample = int(std::upper_bound(longitude_edges.begin(), longitude_edges.end(), low) -
                                     longitude_edges.begin()) - 1;
                    for (sample = std::max(sample, 0);
                         sample < columns && longitude_edges[std::size_t(sample)] < high; ++sample)
                    {
                        const double overlap =
                            std::min(high, longitude_edges[std::size_t(sample) + 1]) -
                            std::max(low, longitude_edges[std::size_t(sample)]);
                        if (overlap > 0.0)
                            column_overlaps.push_back({sample, overlap});
                    }
                }
                column_begin.back() = int(column_overlaps.size());

                row_begin.assign(std::size_t(row_last - row_first + 2), 0);
                row_overlaps.clear();
                for (int row = row_first; row <= row_last; ++row)
                {
                    row_begin[std::size_t(row - row_first)] = int(row_overlaps.size());
                    const double high = cell_north - (double(row) - 0.5) / pixel_rows;
                    const double low = cell_north - (double(row) + 0.5) / pixel_rows;
                    // Latitude edges descend: the first box whose south edge
                    // lies below this pixel's north edge.
                    int sample = 0;
                    while (sample < rows && latitude_edges[std::size_t(sample) + 1] >= high)
                        ++sample;
                    for (; sample < rows && latitude_edges[std::size_t(sample)] > low; ++sample)
                    {
                        const double overlap =
                            std::min(high, latitude_edges[std::size_t(sample)]) -
                            std::max(low, latitude_edges[std::size_t(sample) + 1]);
                        if (overlap > 0.0)
                            row_overlaps.push_back({sample, overlap});
                    }
                }
                row_begin.back() = int(row_overlaps.size());

                // Separable accumulation: a row run is first summed per box
                // column, then distributed to the box rows the pixel row
                // overlaps.
                const CopernicusRaster::RowRunVisitor visitor =
                    [&](int row, int column, const float *values, int count)
                {
                    int touched_first = columns;
                    int touched_last = -1;
                    for (int index = 0; index < count; ++index)
                    {
                        const float value = values[index];
                        if (std::isnan(value))
                        {
                            ++statistics->no_data_pixel_count;
                            continue;
                        }
                        if (statistics->valid_pixel_count++ == 0)
                        {
                            statistics->minimum_elevation_m = value;
                            statistics->maximum_elevation_m = value;
                        }
                        else
                        {
                            statistics->minimum_elevation_m =
                                std::min(statistics->minimum_elevation_m, value);
                            statistics->maximum_elevation_m =
                                std::max(statistics->maximum_elevation_m, value);
                        }
                        const std::size_t local = std::size_t(column + index - column_first);
                        for (int entry = column_begin[local]; entry < column_begin[local + 1]; ++entry)
                        {
                            const Overlap &overlap = column_overlaps[std::size_t(entry)];
                            row_sums[std::size_t(overlap.sample)] += overlap.weight * double(value);
                            row_weights[std::size_t(overlap.sample)] += overlap.weight;
                            touched_first = std::min(touched_first, overlap.sample);
                            touched_last = std::max(touched_last, overlap.sample);
                        }
                    }
                    if (touched_last < touched_first)
                        return;
                    const std::size_t local_row = std::size_t(row - row_first);
                    for (int entry = row_begin[local_row]; entry < row_begin[local_row + 1]; ++entry)
                    {
                        const Overlap &overlap = row_overlaps[std::size_t(entry)];
                        const std::size_t base = std::size_t(overlap.sample) * std::size_t(columns);
                        for (int sample = touched_first; sample <= touched_last; ++sample)
                        {
                            (*sums)[base + std::size_t(sample)] +=
                                overlap.weight * row_sums[std::size_t(sample)];
                            (*weights)[base + std::size_t(sample)] +=
                                overlap.weight * row_weights[std::size_t(sample)];
                        }
                    }
                    std::fill(row_sums.begin() + touched_first, row_sums.begin() + touched_last + 1, 0.0);
                    std::fill(row_weights.begin() + touched_first,
                              row_weights.begin() + touched_last + 1, 0.0);
                };
                QString read_error;
                if (!source_raster->visitWindow(column_first, column_last, row_first, row_last,
                                                visitor, &read_error))
                {
                    this->fatal_status = TerrainProviderFetchStatus::SourceReadError;
                    this->fatal_error_message = read_error;
                    return false;
                }
            }
        }
        return true;
    }

    // A second, block-wise pass after the normalized grid exists. Compare
    // only native pixel centres inside the tile, not the averaging halo.
    // Precompute fractional grid coordinates per source row/column to avoid
    // Mercator transcendental functions in the per-pixel loop.
    std::optional<TerrainGeometricError> measureGeometricError(
        const TerrainTile &tile, double west, double south, double east, double north)
    {
        if (this->fatal_status.has_value())
            return std::nullopt;
        Detail::TerrainGeometricErrorAccumulator accumulator;
        std::uint32_t missing_cells = 0;
        const double tile_count = std::ldexp(1.0, tile.address.zoom);
        const double grid_cells = double(TerrainTileCellCount);
        const float *grid = tile.elevations_m.constData();
        const int first_south = std::max(-90, int(std::ceil(south)) - 1);
        const int last_south = std::min(89, int(std::ceil(north)) - 1);
        const int first_west = int(std::floor(west));
        const int last_west = int(std::floor(east));
        for (int cell_south = first_south; cell_south <= last_south; ++cell_south)
        {
            for (int unwrapped_west = first_west; unwrapped_west <= last_west; ++unwrapped_west)
            {
                CopernicusSourceAddress address;
                address.south_deg = cell_south;
                address.west_deg = wrappedSourceWest(unwrapped_west);
                CopernicusRaster *source_raster = raster(address);
                if (this->fatal_status.has_value())
                    return std::nullopt;
                if (source_raster == nullptr)
                {
                    ++missing_cells;
                    continue;
                }
                const int width = source_raster->pixelWidth();
                const int height = source_raster->pixelHeight();
                const double cell_west = double(unwrapped_west);
                const double cell_north = double(cell_south + 1);
                // Expand by one index for floating-point boundary rounding;
                // then test the geographic centre itself before visiting.
                const std::function<double(int)> longitude =
                    [&](int column) -> double { return cell_west + double(column) / width; };
                const std::function<double(int)> latitude =
                    [&](int row) -> double { return cell_north - double(row) / height; };
                int first_column = std::max(0, int(std::floor((west - cell_west) * width)));
                int last_column = std::min(width - 1, int(std::ceil((east - cell_west) * width)));
                int first_row = std::max(0, int(std::floor((cell_north - north) * height)));
                int last_row = std::min(height - 1, int(std::ceil((cell_north - south) * height)));
                while (first_column <= last_column && longitude(first_column) < west)
                    ++first_column;
                while (first_column <= last_column && longitude(last_column) > east)
                    --last_column;
                while (first_row <= last_row && latitude(first_row) > north)
                    ++first_row;
                while (first_row <= last_row && latitude(last_row) < south)
                    --last_row;
                if (first_column > last_column || first_row > last_row)
                    continue;
                std::vector<double> xs(std::size_t(last_column - first_column + 1));
                std::vector<double> ys(std::size_t(last_row - first_row + 1));
                for (int column = first_column; column <= last_column; ++column)
                    xs[std::size_t(column - first_column)] = std::clamp(
                        (longitude(column) - west) / (east - west) * grid_cells, 0.0, grid_cells);
                for (int row = first_row; row <= last_row; ++row)
                {
                    const double radians = latitude(row) * std::numbers::pi / 180.0;
                    const double y = (1.0 - std::asinh(std::tan(radians)) / std::numbers::pi) * 0.5;
                    ys[std::size_t(row - first_row)] = std::clamp(
                        (y * tile_count - double(tile.address.y)) * grid_cells, 0.0, grid_cells);
                }
                const CopernicusRaster::RowRunVisitor visitor =
                    [&](int row, int column, const float *values, int count)
                {
                    const double y = ys[std::size_t(row - first_row)];
                    for (int i = 0; i < count; ++i)
                    {
                        const double x = xs[std::size_t(column + i - first_column)];
                        accumulator.observe(values[i], Detail::triangularGridElevation(
                            grid, TerrainTileCellCount, x, y));
                    }
                };
                QString read_error;
                if (!source_raster->visitWindow(first_column, last_column, first_row, last_row,
                                                visitor, &read_error))
                    return std::nullopt;
            }
        }
        TerrainGeometricError result = accumulator.result();
        result.missing_source_cells = missing_cells;
        if (result.compared_pixel_count == 0)
            return std::nullopt;
        return result;
    }

    // Optional statistics must not trigger additional upstream downloads.
    void disableRemoteFetch() { this->allow_remote_fetch = false; }

    std::optional<TerrainProviderFetchStatus> fatalStatus() const
    {
        return this->fatal_status;
    }

    QString fatalErrorMessage() const
    {
        return this->fatal_error_message;
    }

    bool downloadedAnySource() const
    {
        return this->downloaded_any_source;
    }

private:
    CopernicusRaster *raster(const CopernicusSourceAddress &address)
    {
        const QString key = sourceAddressKey(address);
        if (this->unavailable_sources.contains(key))
            return nullptr;
        if (this->unavailable_source_until != nullptr &&
            this->unavailable_source_mutex != nullptr)
        {
            QMutexLocker unavailable_locker(this->unavailable_source_mutex);
            if (this->unavailable_source_until->contains(key))
            {
                const QDateTime retry_after = this->unavailable_source_until->value(key);
                if (QDateTime::currentDateTimeUtc() < retry_after)
                {
                    this->unavailable_sources.insert(key);
                    return nullptr;
                }
                this->unavailable_source_until->remove(key);
            }
        }
        if (this->rasters.contains(key))
            return this->rasters.value(key);

        const SourceLoadResult source_result =
            downloadSourceTile(this->provider_cache_directory, address,
                               this->allow_remote_fetch, this->upstream_mutex,
                               this->upstream_active_replies,
                               this->upstream_cancel_generation,
                               this->request_cancel_generation,
                               this->connect_timeout_ms, this->inactivity_timeout_ms,
                               this->download_deadline_ms);
        if (source_result.status == SourceLoadStatus::Unavailable)
        {
            this->unavailable_sources.insert(key);
            if (source_result.source_confirmed_unavailable &&
                this->unavailable_source_until != nullptr &&
                this->unavailable_source_mutex != nullptr)
            {
                QMutexLocker unavailable_locker(this->unavailable_source_mutex);
                this->unavailable_source_until->insert(
                    key, QDateTime::currentDateTimeUtc().addSecs(3600));
            }
            return nullptr;
        }
        if (source_result.status == SourceLoadStatus::Cancelled)
        {
            this->fatal_status = TerrainProviderFetchStatus::Cancelled;
            this->fatal_error_message = source_result.error_message;
            return nullptr;
        }
        if (source_result.status == SourceLoadStatus::NetworkError)
        {
            this->fatal_status = TerrainProviderFetchStatus::NetworkError;
            this->fatal_error_message = source_result.error_message;
            return nullptr;
        }
        if (source_result.status == SourceLoadStatus::ReadError)
        {
            this->fatal_status = TerrainProviderFetchStatus::SourceReadError;
            this->fatal_error_message = source_result.error_message;
            return nullptr;
        }

        if (source_result.downloaded)
            this->downloaded_any_source = true;

        std::unique_ptr<CopernicusRaster> source_raster =
            std::make_unique<CopernicusRaster>(source_result.path, address);
        QString open_error;
        if (!source_raster->open(&open_error))
        {
            this->fatal_status = TerrainProviderFetchStatus::SourceReadError;
            this->fatal_error_message = open_error;
            return nullptr;
        }

        CopernicusRaster *result = source_raster.get();
        this->owned_rasters.push_back(std::move(source_raster));
        this->rasters.insert(key, result);
        return result;
    }

    std::optional<float> sourceGridValue(const CopernicusSourceAddress &base_address,
                                         int base_width, int base_height,
                                         int column, int row)
    {
        const double longitude_deg = double(base_address.west_deg) +
                                     double(column) / double(base_width);
        const double latitude_deg = double(base_address.south_deg + 1) -
                                    double(row) / double(base_height);
        const CopernicusSourceAddress address =
            sourceAddressForCoordinate(latitude_deg, longitude_deg);
        CopernicusRaster *source_raster = raster(address);
        if (source_raster == nullptr)
            return std::nullopt;

        const double source_column =
            (longitude_deg - double(address.west_deg)) * double(source_raster->pixelWidth());
        const double source_row =
            (double(address.south_deg + 1) - latitude_deg) * double(source_raster->pixelHeight());
        const int resolved_column = std::clamp(
            int(std::llround(source_column)), 0, source_raster->pixelWidth() - 1);
        const int resolved_row = std::clamp(
            int(std::llround(source_row)), 0, source_raster->pixelHeight() - 1);

        QString pixel_error;
        const std::optional<float> value =
            source_raster->pixel(resolved_column, resolved_row, &pixel_error);
        if (!value.has_value() && !pixel_error.isEmpty())
        {
            this->fatal_status = TerrainProviderFetchStatus::SourceReadError;
            this->fatal_error_message = pixel_error;
        }
        return value;
    }

    QString provider_cache_directory;
    bool allow_remote_fetch = false;
    bool downloaded_any_source = false;
    QHash<QString, QDateTime> *unavailable_source_until = nullptr;
    QMutex *unavailable_source_mutex = nullptr;
    QMutex *upstream_mutex = nullptr;
    QSet<QNetworkReply *> *upstream_active_replies = nullptr;
    quint64 *upstream_cancel_generation = nullptr;
    quint64 request_cancel_generation = 0;
    int connect_timeout_ms = 30000;
    int inactivity_timeout_ms = 120000;
    int download_deadline_ms = 1800000;
    QHash<QString, CopernicusRaster *> rasters;
    std::vector<std::unique_ptr<CopernicusRaster>> owned_rasters;
    QSet<QString> unavailable_sources;
    std::optional<TerrainProviderFetchStatus> fatal_status;
    QString fatal_error_message;
};

void coordinateForNormalizedGridSample(const TerrainTileAddress &address,
                                       int column, int row,
                                       double *latitude_deg, double *longitude_deg)
{
    const double tile_count = std::ldexp(1.0, address.zoom);
    const double tile_x = double(address.x) +
                          double(column) / double(TerrainTileCellCount);
    const double tile_y = double(address.y) +
                          double(row) / double(TerrainTileCellCount);

    *longitude_deg = tile_x / tile_count * 360.0 - 180.0;
    const double mercator_y = std::numbers::pi * (1.0 - 2.0 * tile_y / tile_count);
    *latitude_deg = std::atan(std::sinh(mercator_y)) * 180.0 / std::numbers::pi;
}

// Below the provider's native zoom a normalized sample is the area average
// of the source over its sample box (see fetchTile()). At the native zoom the
// sample spacing matches the source spacing and samples stay bilinear.
bool normalizedTileUsesAreaAverage(const TerrainTileAddress &address)
{
    return address.zoom < CopernicusMaximumNormalizedZoom;
}

// Sample box edges of a normalized tile: box (row r, column c) is centred on
// grid sample (r, c) and spans half a sample spacing to each side in XYZ
// space, so the boxes of a zoom level tile the plane and adjacent tiles
// compute identical boxes, hence identical values, for their shared edge
// samples. Longitudes ascend (unwrapped past +-180), latitudes descend.
void normalizedTileSampleEdges(const TerrainTileAddress &address,
                               std::vector<double> *longitude_edges,
                               std::vector<double> *latitude_edges)
{
    const double tile_count = std::ldexp(1.0, address.zoom);
    longitude_edges->resize(std::size_t(TerrainTileGridSize) + 1);
    latitude_edges->resize(std::size_t(TerrainTileGridSize) + 1);
    for (int edge = 0; edge <= TerrainTileGridSize; ++edge)
    {
        const double offset = (double(edge) - 0.5) / double(TerrainTileCellCount);
        (*longitude_edges)[std::size_t(edge)] =
            (double(address.x) + offset) / tile_count * 360.0 - 180.0;
        const double mercator_y =
            std::numbers::pi * (1.0 - 2.0 * (double(address.y) + offset) / tile_count);
        (*latitude_edges)[std::size_t(edge)] =
            std::atan(std::sinh(mercator_y)) * 180.0 / std::numbers::pi;
    }
}

// The source cells read while normalizing a tile: the tile (or, when area
// averaged, its sample boxes, which reach half a spacing beyond it) plus the
// neighbour cells that bilinear interpolation and pixel footprints reach at
// the coarsest GLO-30 column spacing. Longitudes past +-180 deg wrap.
void normalizedTileSourceAddresses(const TerrainTileAddress &address,
                                   QHash<QString, CopernicusSourceAddress> *addresses)
{
    double north_deg = 0.0;
    double west_deg = 0.0;
    double south_deg = 0.0;
    double east_deg = 0.0;
    coordinateForNormalizedGridSample(address, 0, 0, &north_deg, &west_deg);
    coordinateForNormalizedGridSample(address, TerrainTileCellCount,
                                      TerrainTileCellCount, &south_deg, &east_deg);
    if (normalizedTileUsesAreaAverage(address))
    {
        std::vector<double> longitude_edges;
        std::vector<double> latitude_edges;
        normalizedTileSampleEdges(address, &longitude_edges, &latitude_edges);
        west_deg = std::min(west_deg, longitude_edges.front());
        east_deg = std::max(east_deg, longitude_edges.back());
        north_deg = std::max(north_deg, latitude_edges.front());
        south_deg = std::min(south_deg, latitude_edges.back());
    }
    const int south = sourceSouthForLatitude(
        std::max(-90.0, south_deg - SourceNeighbourLatitudeMarginDeg));
    const int north = sourceSouthForLatitude(
        std::min(90.0, north_deg + SourceNeighbourLatitudeMarginDeg));
    const int west = int(std::floor(west_deg - SourceNeighbourLongitudeMarginDeg));
    const int east = int(std::floor(east_deg + SourceNeighbourLongitudeMarginDeg));
    for (int latitude = south; latitude <= north; ++latitude)
    {
        for (int longitude = west; longitude <= east; ++longitude)
            insertSourceAddress(addresses, {latitude, wrappedSourceWest(longitude)});
    }
}
}


namespace Internal
{
bool fetchCopernicusSourceForIntegrationTest(const QString &directory,
                                             const QUrl &source_url,
                                             QString *error_message,
                                             int connect_timeout_ms,
                                             int inactivity_timeout_ms,
                                             int download_deadline_ms,
                                             int cancel_after_ms)
{
    const CopernicusSourceAddress address{50, 8};
    QMutex upstream_mutex;
    QSet<QNetworkReply *> active_replies;
    quint64 cancel_generation = 0;
    QTimer cancellation_timer;
    cancellation_timer.setSingleShot(true);
    if (cancel_after_ms >= 0)
    {
        QObject::connect(&cancellation_timer, &QTimer::timeout,
                         &cancellation_timer, [&]()
        {
            QMutexLocker locker(&upstream_mutex);
            ++cancel_generation;
            for (QNetworkReply *raw_reply : active_replies)
            {
                QPointer<QNetworkReply> reply(raw_reply);
                QMetaObject::invokeMethod(raw_reply, [reply]()
                {
                    if (!reply.isNull() && !reply->isFinished())
                        reply->abort();
                }, Qt::QueuedConnection);
            }
        });
        cancellation_timer.start(cancel_after_ms);
    }
    const SourceLoadResult result = downloadSourceTile(directory, address, true,
        &upstream_mutex, &active_replies, &cancel_generation, 0,
        connect_timeout_ms, inactivity_timeout_ms,
        download_deadline_ms, source_url);
    cancellation_timer.stop();
    if (error_message != nullptr)
        *error_message = result.error_message;
    return result.status == SourceLoadStatus::Ready;
}
}

CopernicusTerrainProvider::CopernicusTerrainProvider(
    int connect_timeout_seconds, int inactivity_timeout_seconds,
    int download_deadline_seconds, const QUrl &integration_source_url)
    : connect_timeout_ms(std::max(1, connect_timeout_seconds) * 1000),
      inactivity_timeout_ms(std::max(1, inactivity_timeout_seconds) * 1000),
      download_deadline_ms(std::max(1, download_deadline_seconds) * 1000),
      integration_source_url(integration_source_url)
{
}

QString CopernicusTerrainProvider::providerId() const
{
    return QStringLiteral("copernicus");
}

QVector<TerrainDatasetInfo> CopernicusTerrainProvider::datasets() const
{
    TerrainDatasetInfo info;
    info.dataset = CopernicusDataset;
    info.provider = providerId();
    info.nominal_resolution_m = CopernicusNominalResolutionM;
    info.vertical_datum = TerrainVerticalDatum::Egm2008;
    // Copernicus DEM is a surface model: vegetation and buildings included.
    info.surface_model = TerrainSurfaceModel::Dsm;
    info.minimum_zoom = CopernicusMinimumNormalizedZoom;
    // Zoom 14 spaces the 65x65 grid at about the 30 m source scale
    // (docs/terrain-providers.md), so it is the native detail.
    info.maximum_zoom = CopernicusMaximumNormalizedZoom;
    return QVector<TerrainDatasetInfo>{info};
}

bool CopernicusTerrainProvider::supportsDataset(const QString &dataset) const
{
    return dataset == CopernicusDataset;
}

bool CopernicusTerrainProvider::supportsAddress(const QString &dataset,
                                                const TerrainTileAddress &address) const
{
    return supportsDataset(dataset) && isValidTerrainTileAddress(address) &&
           address.zoom >= CopernicusMinimumNormalizedZoom &&
           address.zoom <= CopernicusMaximumNormalizedZoom;
}

TerrainProviderFetchResult CopernicusTerrainProvider::acquireTileSources(
    const QString &dataset, const TerrainTileAddress &address,
    const QString &provider_cache_directory, bool allow_remote_fetch,
    const std::shared_ptr<std::atomic_bool> &cancel_requested)
{
    TerrainProviderFetchResult result;
    result.status = TerrainProviderFetchStatus::Ready;
    if (cancel_requested && cancel_requested->load(std::memory_order_acquire))
    {
        result.status = TerrainProviderFetchStatus::Cancelled;
        return result;
    }
    if (!supportsAddress(dataset, address) || !allow_remote_fetch)
        return result;

    quint64 request_generation = 0;
    {
        QMutexLocker locker(&this->upstream_mutex);
        request_generation = this->upstream_cancel_generation;
    }
    QHash<QString, CopernicusSourceAddress> source_addresses;
    normalizedTileSourceAddresses(address, &source_addresses);
    for (QHash<QString, CopernicusSourceAddress>::const_iterator it = source_addresses.cbegin();
         it != source_addresses.cend(); ++it)
    {
        if (isSourceConfirmedUnavailable(it.key()))
            continue;
        const SourceLoadResult acquired = downloadSourceTile(
            provider_cache_directory, it.value(), true, &this->upstream_mutex,
            &this->upstream_active_replies, &this->upstream_cancel_generation,
            request_generation, this->connect_timeout_ms, this->inactivity_timeout_ms,
            this->download_deadline_ms, this->integration_source_url, cancel_requested);
        if (acquired.status == SourceLoadStatus::Unavailable &&
            acquired.source_confirmed_unavailable)
            markSourceConfirmedUnavailable(it.key());
        if (acquired.status == SourceLoadStatus::Cancelled ||
            acquired.status == SourceLoadStatus::NetworkError ||
            acquired.status == SourceLoadStatus::ReadError)
        {
            result.status = acquired.status == SourceLoadStatus::Cancelled
                ? TerrainProviderFetchStatus::Cancelled
                : acquired.status == SourceLoadStatus::NetworkError
                    ? TerrainProviderFetchStatus::NetworkError
                    : TerrainProviderFetchStatus::SourceReadError;
            result.error_message = acquired.error_message;
            return result;
        }
        // Missing upstream cells are allowed: the CPU stage produces NoData
        // where necessary, just as the original synchronous provider did.
    }
    return result;
}

TerrainProviderFetchResult CopernicusTerrainProvider::fetchTile(
    const QString &dataset, const TerrainTileAddress &address,
    const QString &provider_cache_directory, bool allow_remote_fetch)
{
    TerrainProviderFetchResult result;
    if (!supportsDataset(dataset))
    {
        result.status = TerrainProviderFetchStatus::UnsupportedDataset;
        result.error_message = QStringLiteral("Copernicus provider does not support dataset: %1")
                                   .arg(dataset);
        return result;
    }
    if (!supportsAddress(dataset, address))
    {
        result.status = TerrainProviderFetchStatus::UnsupportedAddress;
        result.error_message = QStringLiteral(
            "Copernicus GLO-30 normalization supports XYZ zoom levels %1 through %2")
                                   .arg(CopernicusMinimumNormalizedZoom)
                                   .arg(CopernicusMaximumNormalizedZoom);
        return result;
    }

    quint64 request_cancel_generation = 0;
    {
        QMutexLocker locker(&this->upstream_mutex);
        request_cancel_generation = this->upstream_cancel_generation;
    }

    CopernicusRasterSet raster_set(provider_cache_directory, allow_remote_fetch,
                                    &this->unavailable_source_until,
                                    &this->unavailable_source_mutex,
                                    &this->upstream_mutex,
                                    &this->upstream_active_replies,
                                    &this->upstream_cancel_generation,
                                    request_cancel_generation,
                                    this->connect_timeout_ms, this->inactivity_timeout_ms,
                                    this->download_deadline_ms);
    TerrainTile tile;
    tile.address = address;
    tile.dataset = dataset;
    tile.nominal_resolution_m = CopernicusNominalResolutionM;
    tile.vertical_datum = TerrainVerticalDatum::Egm2008;
    tile.elevations_m.resize(TerrainTileSampleCount);

    // Below the native zoom a sample stands for its whole sample box (up to
    // ~2.4 km at zoom 8 versus 30 m source pixels). Point samples there alias:
    // ridges, peaks and valleys between samples are lost or land at random.
    // The box's area average is what the renderer, and every coarser DEM
    // level it chooses, should see. A box smaller than one source pixel
    // (high latitudes, zoom 13) keeps the bilinear point sample, which is the
    // better estimate there; the choice depends only on the sample itself, so
    // tiles sharing an edge sample still agree.
    const bool area_average = normalizedTileUsesAreaAverage(address);
    std::vector<double> longitude_edges;
    std::vector<double> latitude_edges;
    std::vector<double> box_sums;
    std::vector<double> box_weights;
    TerrainSourceStatistics source_statistics;
    if (area_average)
    {
        normalizedTileSampleEdges(address, &longitude_edges, &latitude_edges);
        if (!raster_set.accumulateAreaAverages(longitude_edges, latitude_edges,
                                               &box_sums, &box_weights, &source_statistics))
        {
            result.status = raster_set.fatalStatus().value_or(
                TerrainProviderFetchStatus::SourceReadError);
            result.error_message = raster_set.fatalErrorMessage();
            return result;
        }
    }

    int finite_samples = 0;
    for (int row = 0; row < TerrainTileGridSize; ++row)
    {
        for (int column = 0; column < TerrainTileGridSize; ++column)
        {
            double latitude_deg = 0.0;
            double longitude_deg = 0.0;
            coordinateForNormalizedGridSample(address, column, row,
                                              &latitude_deg, &longitude_deg);
            std::optional<float> elevation_m;
            bool point_sample = !area_average;
            if (area_average)
            {
                const std::size_t box = std::size_t(row) * std::size_t(TerrainTileGridSize) +
                                        std::size_t(column);
                double pixel_width_deg = 0.0;
                double pixel_height_deg = 0.0;
                const bool box_covers_pixel =
                    !raster_set.pixelSizeAt(latitude_deg, longitude_deg,
                                            &pixel_width_deg, &pixel_height_deg) ||
                    (longitude_edges[std::size_t(column) + 1] - longitude_edges[std::size_t(column)] >=
                         pixel_width_deg &&
                     latitude_edges[std::size_t(row)] - latitude_edges[std::size_t(row) + 1] >=
                         pixel_height_deg);
                if (box_covers_pixel && box_weights[box] > 0.0)
                    elevation_m = float(box_sums[box] / box_weights[box]);
                else if (!box_covers_pixel)
                    point_sample = true;
            }
            if (point_sample)
                elevation_m = raster_set.sample(latitude_deg, longitude_deg);

            const int index = row * TerrainTileGridSize + column;
            if (elevation_m.has_value())
            {
                tile.elevations_m[index] = elevation_m.value();
                ++finite_samples;
            }
            else
            {
                tile.elevations_m[index] = std::numeric_limits<float>::quiet_NaN();
            }

            if (raster_set.fatalStatus().has_value())
            {
                result.status = raster_set.fatalStatus().value();
                result.error_message = raster_set.fatalErrorMessage();
                return result;
            }
        }
    }

    if (finite_samples == 0)
    {
        result.status = TerrainProviderFetchStatus::SourceUnavailable;
        result.error_message = QStringLiteral(
            "Copernicus GLO-30 has no public source data for normalized tile %1/%2/%3")
                                   .arg(address.zoom)
                                   .arg(address.x)
                                   .arg(address.y);
        return result;
    }

    QString validation_error;
    if (!isValidTerrainTile(tile, &validation_error))
    {
        result.status = TerrainProviderFetchStatus::ConversionError;
        result.error_message = QStringLiteral("Copernicus normalized terrain tile is invalid: %1")
                                   .arg(validation_error);
        return result;
    }

    result.status = TerrainProviderFetchStatus::Ready;
    result.tile = tile;
    result.origin = raster_set.downloadedAnySource()
        ? TerrainDataOrigin::Remote
        : TerrainDataOrigin::Cache;

    // At native zoom the normalized samples are bilinear. Scan the tile's
    // geographic footprint separately for native extrema, reusing decoded
    // blocks. This optional diagnostic must not change the successful tile
    // result or cause new upstream downloads if the extra scan fails.
    bool statistics_ready = area_average;
    if (!area_average)
    {
        double north = 0.0, west = 0.0, south = 0.0, east = 0.0;
        coordinateForNormalizedGridSample(address, 0, 0, &north, &west);
        coordinateForNormalizedGridSample(address, TerrainTileCellCount,
                                          TerrainTileCellCount, &south, &east);
        raster_set.disableRemoteFetch();
        statistics_ready = raster_set.accumulateAreaAverages(
            {west, east}, {north, south}, &box_sums, &box_weights, &source_statistics);
    }
    if (statistics_ready && source_statistics.valid_pixel_count != 0)
        result.source_statistics = source_statistics;

    // Error metadata is optional, just like native extrema. Never fetch
    // additional sources or invalidate an already successful tile for it.
    double north = 0.0, west = 0.0, south = 0.0, east = 0.0;
    coordinateForNormalizedGridSample(address, 0, 0, &north, &west);
    coordinateForNormalizedGridSample(address, TerrainTileCellCount,
                                      TerrainTileCellCount, &south, &east);
    raster_set.disableRemoteFetch();
    result.geometric_error = raster_set.measureGeometricError(tile, west, south, east, north);
    result.tile->source_statistics = result.source_statistics;
    result.tile->geometric_error = result.geometric_error;
    return result;
}

TerrainProviderFetchResult CopernicusTerrainProvider::acquireGridSources(
    const TerrainAnalysisGridRequest &request,
    const QString &provider_cache_directory, bool allow_remote_fetch,
    const std::shared_ptr<std::atomic_bool> &cancel_requested)
{
    TerrainProviderFetchResult result;
    result.status = TerrainProviderFetchStatus::Ready;
    if (cancel_requested && cancel_requested->load(std::memory_order_acquire))
    {
        result.status = TerrainProviderFetchStatus::Cancelled;
        return result;
    }
    if (!allow_remote_fetch)
        return result;
    if (!supportsDataset(request.dataset))
    {
        result.status = TerrainProviderFetchStatus::UnsupportedDataset;
        result.error_message = QStringLiteral("Unknown Copernicus terrain dataset");
        return result;
    }
    if (!validAnalysisGridRequest(request))
    {
        result.status = TerrainProviderFetchStatus::UnsupportedAddress;
        result.error_message = QStringLiteral("Invalid source raster window (1..512 cells per axis)");
        return result;
    }
    // Match fetchAnalysisGrid's native sample centres exactly. A grid may
    // be sparse across a large box; downloading the entire box would consume
    // vastly more bandwidth than the actual computation requires.
    QHash<QString, CopernicusSourceAddress> source_addresses;
    if (!analysisGridSourceAddresses(request, &source_addresses))
    {
        result.status = TerrainProviderFetchStatus::UnsupportedAddress;
        result.error_message = analysisGridTooLargeMessage();
        return result;
    }
    quint64 request_generation = 0;
    {
        QMutexLocker locker(&this->upstream_mutex);
        request_generation = this->upstream_cancel_generation;
    }
    for (QHash<QString, CopernicusSourceAddress>::const_iterator it = source_addresses.cbegin();
         it != source_addresses.cend(); ++it)
    {
        if (isSourceConfirmedUnavailable(it.key()))
            continue;
        const SourceLoadResult acquired = downloadSourceTile(
            provider_cache_directory, it.value(), true, &this->upstream_mutex,
            &this->upstream_active_replies, &this->upstream_cancel_generation,
            request_generation, this->connect_timeout_ms, this->inactivity_timeout_ms,
            this->download_deadline_ms, this->integration_source_url, cancel_requested);
        if (acquired.status == SourceLoadStatus::Unavailable &&
            acquired.source_confirmed_unavailable)
            markSourceConfirmedUnavailable(it.key());
        if (acquired.status == SourceLoadStatus::Cancelled ||
            acquired.status == SourceLoadStatus::NetworkError ||
            acquired.status == SourceLoadStatus::ReadError)
        {
            result.status = acquired.status == SourceLoadStatus::Cancelled
                ? TerrainProviderFetchStatus::Cancelled
                : acquired.status == SourceLoadStatus::NetworkError
                    ? TerrainProviderFetchStatus::NetworkError
                    : TerrainProviderFetchStatus::SourceReadError;
            result.error_message = acquired.error_message;
            return result;
        }
        // Unavailable source cells are represented as NaN by the CPU stage.
    }
    return result;
}

TerrainAnalysisGridResult CopernicusTerrainProvider::fetchAnalysisGrid(
    const TerrainAnalysisGridRequest &request,
    const QString &provider_cache_directory, bool allow_remote_fetch)
{
    TerrainAnalysisGridResult result;
    const TerrainGeographicBox &box = request.bounds;
    if (!supportsDataset(request.dataset))
    {
        result.status = TerrainProviderFetchStatus::UnsupportedDataset;
        result.error_message = QStringLiteral("Unknown Copernicus terrain dataset");
        return result;
    }
    if (!validAnalysisGridRequest(request))
    {
        result.status = TerrainProviderFetchStatus::UnsupportedAddress;
        result.error_message = QStringLiteral("Invalid source raster window (1..512 cells per axis)");
        return result;
    }
    // Every source cell stays open until the grid is complete; the cap also
    // bounds file descriptors and decode buffers for in-process callers.
    QHash<QString, CopernicusSourceAddress> source_addresses;
    if (!analysisGridSourceAddresses(request, &source_addresses))
    {
        result.status = TerrainProviderFetchStatus::UnsupportedAddress;
        result.error_message = analysisGridTooLargeMessage();
        return result;
    }
    quint64 request_generation = 0;
    {
        QMutexLocker locker(&this->upstream_mutex);
        request_generation = this->upstream_cancel_generation;
    }
    CopernicusRasterSet rasters(provider_cache_directory, allow_remote_fetch,
                               &this->unavailable_source_until,
                               &this->unavailable_source_mutex,
                               &this->upstream_mutex,
                               &this->upstream_active_replies,
                               &this->upstream_cancel_generation,
                               request_generation,
                               this->connect_timeout_ms, this->inactivity_timeout_ms,
                               this->download_deadline_ms);
    if (request.native_aligned)
    {
        // Native spacing comes from the actual source raster dimensions, not
        // the nominal resolution in metres or the normalized terrain pyramid.
        double dx = 0.0, dy = 0.0;
        if (!rasters.pixelSizeAt((box.north_deg + box.south_deg) * 0.5,
                                 (box.west_deg + box.east_deg) * 0.5, &dx, &dy))
        {
            result.status = rasters.fatalStatus().value_or(TerrainProviderFetchStatus::SourceUnavailable);
            result.error_message = rasters.fatalStatus().has_value() ? rasters.fatalErrorMessage()
                : QStringLiteral("No native DEM grid at the requested window");
            return result;
        }

        // Every source's NW sample lies on the integer-degree lattice.
        // Select all sample footprints with positive overlap with the box.
        // Work in integer sample indices, with y increasing southward.
        const auto first = [](double coordinate, double step) {
            return std::int64_t(std::floor(coordinate / step + 0.5 + 1e-8));
        };
        const auto end = [](double coordinate, double step) {
            return std::int64_t(std::ceil(coordinate / step + 0.5 - 1e-8));
        };
        const auto x0 = first(box.west_deg, dx);
        const auto y0 = first(-box.north_deg, dy);
        const auto x1 = end(box.east_deg, dx);
        const auto y1 = end(-box.south_deg, dy);
        if (x1 <= x0 || y1 <= y0 || x1 - x0 > request.columns || y1 - y0 > request.rows ||
            x0 * dx < -180.0 || (x1 - 1) * dx >= 180.0)
        {
            result.status = TerrainProviderFetchStatus::UnsupportedAddress;
            result.error_message = QStringLiteral("Native DEM window exceeds sample limits or crosses the antimeridian; split the window");
            return result;
        }
        const TerrainNativeGridGeometry geometry{x0 * dx, -y0 * dy, dx, dy,
                                                   int(x1 - x0), int(y1 - y0)};
        result.elevations_m.resize(geometry.columns * geometry.rows);
        for (int row = 0; row < geometry.rows; ++row)
        {
            const double latitude = -(y0 + row) * dy;
            for (int column = 0; column < geometry.columns; ++column)
            {
                const double raw_longitude = (x0 + column) * dx;
                const double longitude = std::abs(raw_longitude - std::round(raw_longitude)) < 1e-12
                    ? std::round(raw_longitude) : raw_longitude;
                double sample_dx = 0.0, sample_dy = 0.0;
                // Refuse to mix source lattices or infer spacing from an absent
                // source. Consumers can split at the source-grid boundary.
                if (!rasters.pixelSizeAt(latitude, longitude, &sample_dx, &sample_dy) ||
                    sample_dx != dx || sample_dy != dy)
                {
                    result.status = rasters.fatalStatus().value_or(
                        sample_dx == 0.0 ? TerrainProviderFetchStatus::SourceUnavailable
                                         : TerrainProviderFetchStatus::UnsupportedAddress);
                    result.error_message = rasters.fatalStatus().has_value() ? rasters.fatalErrorMessage()
                        : QStringLiteral("Native DEM window contains missing source coverage or different native grid spacing; split the window");
                    result.elevations_m.clear();
                    return result;
                }
                const auto elevation = rasters.sampleNative(latitude, longitude);
                if (rasters.fatalStatus().has_value())
                {
                    result.status = *rasters.fatalStatus();
                    result.error_message = rasters.fatalErrorMessage();
                    result.elevations_m.clear();
                    return result;
                }
                result.elevations_m[row * geometry.columns + column] =
                    elevation.value_or(std::numeric_limits<float>::quiet_NaN());
            }
        }
        result.native_geometry = geometry;
        result.status = TerrainProviderFetchStatus::Ready;
        result.vertical_datum = TerrainVerticalDatum::Egm2008;
        result.origin = rasters.downloadedAnySource() ? TerrainDataOrigin::Remote : TerrainDataOrigin::Cache;
        return result;
    }
    const double longitude_step = (box.east_deg - box.west_deg) / double(request.columns);
    const double latitude_step = (box.north_deg - box.south_deg) / double(request.rows);
    result.elevations_m.resize(request.columns * request.rows);
    std::size_t valid_cells = 0;
    for (int row = 0; row < request.rows; ++row)
    {
        const double latitude = box.north_deg - (double(row) + 0.5) * latitude_step;
        for (int column = 0; column < request.columns; ++column)
        {
            const double longitude = box.west_deg + (double(column) + 0.5) * longitude_step;
            const std::optional<float> elevation = rasters.sampleNative(latitude, longitude);
            result.elevations_m[row * request.columns + column] = elevation.value_or(
                std::numeric_limits<float>::quiet_NaN());
            if (elevation.has_value())
                ++valid_cells;
            if (rasters.fatalStatus().has_value())
            {
                result.status = rasters.fatalStatus().value();
                result.error_message = rasters.fatalErrorMessage();
                result.elevations_m.clear();
                return result;
            }
        }
    }
    if (valid_cells == 0)
    {
        result.status = TerrainProviderFetchStatus::SourceUnavailable;
        result.error_message = QStringLiteral("No Copernicus DEM coverage for the requested window");
        result.elevations_m.clear();
        return result;
    }
    result.status = TerrainProviderFetchStatus::Ready;
    result.vertical_datum = TerrainVerticalDatum::Egm2008;
    result.origin = rasters.downloadedAnySource()
        ? TerrainDataOrigin::Remote : TerrainDataOrigin::Cache;
    return result;
}

bool CopernicusTerrainProvider::tileSourcesAvailableLocally(
    const QString &dataset, const TerrainTileAddress &address,
    const QString &provider_cache_directory) const
{
    if (!supportsAddress(dataset, address))
        return false;
    QHash<QString, CopernicusSourceAddress> source_addresses;
    normalizedTileSourceAddresses(address, &source_addresses);
    for (QHash<QString, CopernicusSourceAddress>::const_iterator it = source_addresses.cbegin();
         it != source_addresses.cend(); ++it)
    {
        if (!sourceCellAvailableLocally(provider_cache_directory, it.value()) &&
            !isSourceConfirmedUnavailable(it.key()))
            return false;
    }
    return true;
}

bool CopernicusTerrainProvider::gridSourcesAvailableLocally(
    const TerrainAnalysisGridRequest &request, const QString &provider_cache_directory) const
{
    if (!supportsDataset(request.dataset) || !validAnalysisGridRequest(request))
        return false;
    QHash<QString, CopernicusSourceAddress> source_addresses;
    // An oversized grid is rejected without any acquisition: no remote stage.
    if (!analysisGridSourceAddresses(request, &source_addresses))
        return true;
    for (QHash<QString, CopernicusSourceAddress>::const_iterator it = source_addresses.cbegin();
         it != source_addresses.cend(); ++it)
    {
        if (!sourceCellAvailableLocally(provider_cache_directory, it.value()) &&
            !isSourceConfirmedUnavailable(it.key()))
            return false;
    }
    return true;
}

bool CopernicusTerrainProvider::isSourceConfirmedUnavailable(const QString &source_key) const
{
    QMutexLocker locker(&this->unavailable_source_mutex);
    const QHash<QString, QDateTime>::const_iterator it =
        this->unavailable_source_until.constFind(source_key);
    return it != this->unavailable_source_until.cend() &&
           QDateTime::currentDateTimeUtc() < it.value();
}

void CopernicusTerrainProvider::markSourceConfirmedUnavailable(const QString &source_key)
{
    QMutexLocker locker(&this->unavailable_source_mutex);
    this->unavailable_source_until.insert(source_key,
                                          QDateTime::currentDateTimeUtc().addSecs(3600));
}

TerrainUpstreamActivity CopernicusTerrainProvider::upstreamActivity() const
{
    QMutexLocker locker(&this->upstream_mutex);
    TerrainUpstreamActivity activity;
    activity.active = this->upstream_active_replies.size();
    return activity;
}

void CopernicusTerrainProvider::cancelUpstreamDownloads()
{
    QMutexLocker locker(&this->upstream_mutex);
    ++this->upstream_cancel_generation;
    for (QNetworkReply *raw_reply : this->upstream_active_replies)
    {
        QPointer<QNetworkReply> reply(raw_reply);
        QMetaObject::invokeMethod(raw_reply, [reply]()
        {
            if (!reply.isNull() && !reply->isFinished())
                reply->abort();
        }, Qt::QueuedConnection);
    }
}

TerrainSourceDeletionResult CopernicusTerrainProvider::deleteSourceData(
    const QString &dataset, const TerrainGeographicBox &box,
    const QString &provider_cache_directory)
{
    TerrainSourceDeletionResult result;
    if (!supportsDataset(dataset))
    {
        result.ok = false;
        result.error_message = QStringLiteral("Copernicus provider does not support dataset: %1")
                                   .arg(dataset);
        return result;
    }
    if (!std::isfinite(box.west_deg) || !std::isfinite(box.east_deg) ||
        !std::isfinite(box.south_deg) || !std::isfinite(box.north_deg) ||
        box.east_deg <= box.west_deg || box.north_deg <= box.south_deg ||
        provider_cache_directory.trimmed().isEmpty())
    {
        result.ok = false;
        result.error_message = QStringLiteral("Invalid Copernicus source deletion area");
        return result;
    }

    // The 1 x 1 degree source cells with a part of positive area inside the
    // box. A box edge exactly on a cell border does not take the neighbour
    // cell: floor() of the south/west edge, ceil() - 1 of the north/east one.
    const int south_first = std::clamp(int(std::floor(box.south_deg)), -90, 89);
    const int south_last = std::clamp(int(std::ceil(box.north_deg)) - 1, -90, 89);
    int west_first = int(std::floor(box.west_deg));
    int west_last = int(std::ceil(box.east_deg)) - 1;
    if (west_last - west_first + 1 >= 360)
    {
        west_first = -180;
        west_last = 179;
    }

    for (int south_deg = south_first; south_deg <= south_last; ++south_deg)
    {
        for (int unwrapped_west_deg = west_first; unwrapped_west_deg <= west_last; ++unwrapped_west_deg)
        {
            // Unwrapped longitudes (antimeridian boxes) back into -180..179.
            int west_deg = (unwrapped_west_deg + 180) % 360;
            if (west_deg < 0)
                west_deg += 360;
            west_deg -= 180;

            CopernicusSourceAddress address;
            address.south_deg = south_deg;
            address.west_deg = west_deg;

            // A confirmed-unavailable cell (ocean, no public tile) is asked
            // for again after the deletion instead of after its hour.
            {
                QMutexLocker unavailable_locker(&this->unavailable_source_mutex);
                this->unavailable_source_until.remove(sourceAddressKey(address));
            }

            const QString path = sourceTileCachePath(provider_cache_directory, address);
            if (!QFileInfo::exists(path))
                continue;

            // downloadSourceTile() holds this lock while it checks for and
            // fills the file. Held longer than a moment means a download is
            // running: that file is new data, keep it.
            QLockFile source_lock(path + QStringLiteral(".lock"));
            // A valid slow transfer can outlast the former fixed ten-minute stale-lock
    // threshold. Do not allow another process to consider its source lock stale
    // before the configured download deadline plus cleanup grace.
    const qint64 source_stale_lock_ms = std::max(
        qint64(ProviderSourceMinimumStaleLockMs),
        qint64(download_deadline_ms) + ProviderSourceLockGraceMs);
    source_lock.setStaleLockTime(int(std::min(
        source_stale_lock_ms, qint64(std::numeric_limits<int>::max()))));
            if (!source_lock.tryLock(1000))
                continue;

            if (QFile::remove(path))
            {
                ++result.deleted_count;
                continue;
            }

            // Windows: a raster another request is normalizing from right now
            // is open and cannot be removed. Report it, carry on with the rest.
            result.ok = false;
            if (result.error_message.isEmpty())
            {
                result.error_message =
                    QStringLiteral("Failed to delete Copernicus provider cache file: %1").arg(path);
            }
        }
    }

    return result;
}

} // namespace Aowis::Map
