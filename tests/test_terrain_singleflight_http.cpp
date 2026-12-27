#include "server.h"
#include <aowis/map/terrain_data.h>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QDir>
#include <QFileInfo>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QtEndian>
#include <tiffio.h>
#include <cstring>
#include <QSaveFile>
#include <QEventLoop>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSemaphore>
#include <QHash>
#include <QSet>
#include <QTcpServer>
#include <QTcpSocket>
#include <atomic>
#include <future>
#include <thread>
#include <QTemporaryDir>
#include <QThread>
#include <QUrl>

#include <iostream>
#include <utility>

// Inspect only the single-flight registry and server-owned terrain worker pool.
// Production builds do not expose any additional HTTP or configuration controls.
class TerrainSingleFlightTestAccess
{
public:
    static void blockWorker(Server &server, QSemaphore &entered, QSemaphore &release)
    {
        server.terrain_worker_pool.start([&entered, &release]()
        {
            entered.release();
            release.acquire();
        });
    }

    static QFuture<QHttpServerResponse> submitTileDirect(
        Server &server, const QString &dataset, int zoom, int x, int y)
    {
        return server.submitTerrainTile(dataset, zoom, x, y);
    }

    static QFuture<QHttpServerResponse> submitElevationDirect(Server &server)
    {
        return server.submitTerrainElevation(
            QStringLiteral("copernicus-glo30"), 48.0, 11.0, std::nullopt);
    }

    static QFuture<QHttpServerResponse> submitGridDirect(Server &server)
    {
        Aowis::Map::TerrainAnalysisGridRequest request;
        request.dataset = QStringLiteral("copernicus-glo30");
        request.bounds.west_deg = 10.0;
        request.bounds.south_deg = 48.0;
        request.bounds.east_deg = 10.1;
        request.bounds.north_deg = 48.1;
        request.columns = 2;
        request.rows = 2;
        return server.submitTerrainGrid(request);
    }

    static bool reserveRemoteJob(Server &server)
    {
        if (!server.terrain_remote_admission.tryAcquire())
            return false;
        if (!server.terrain_admission.tryAcquire())
        {
            server.terrain_remote_admission.release();
            return false;
        }
        return true;
    }

    static void releaseRemoteJob(Server &server)
    {
        server.terrain_admission.release();
        server.terrain_remote_admission.release();
    }

    static int remoteWorkerLimit(const Server &server)
    {
        return server.terrain_remote_pool.maxThreadCount();
    }

    static void blockRemoteWorker(Server &server, QSemaphore &entered, QSemaphore &release)
    {
        server.terrain_remote_pool.start([&entered, &release]()
        {
            entered.release();
            release.acquire();
        });
    }

    static QString normalizedTilePath(const Server &server, const QString &dataset,
                                      const Aowis::Map::TerrainTileAddress &address)
    {
        return server.terrain_data->normalizedTilePath(dataset, address);
    }

    static quint16 port(const Server &server)
    {
        return server.tcp->serverPort();
    }

    static int waiterCount(const Server &server)
    {
        return server.pending_terrain_tile_count;
    }

    static int uniqueJobCount(const Server &server)
    {
        return server.pending_terrain_tiles.size();
    }

    static std::uint64_t gridReservedBytes(const Server &server)
    {
        return server.terrain_grid_bytes.count();
    }

    static int gridJobs(const Server &server)
    {
        return server.pending_terrain_grids.size();
    }

    static int elevationJobs(const Server &server)
    {
        return server.pending_terrain_elevations.size();
    }

    static int remoteAdmittedJobs(const Server &server)
    {
        return server.terrain_remote_admission.count();
    }

    static int admittedJobs(const Server &server)
    {
        return server.terrain_admission.count();
    }

    static int cancellationCount(const Server &server)
    {
        return server.tile_cancellations.size() +
            server.elevation_cancellations.size() + server.grid_cancellations.size();
    }

    static int trackedWaiterCount(const Server &server)
    {
        return server.terrain_waiter_sockets.size();
    }
};

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    // Keep the normal CTest run quick; override for prolonged lifecycle stress.
    // A single repetition includes orphan replacement, selective remote abort,
    // and two simultaneous stalled downloads canceled by server shutdown.
    bool repetitions_valid = false;
    const int requested_repetitions = qEnvironmentVariableIntValue(
        "AOWIS_TERRAIN_LIFECYCLE_REPETITIONS", &repetitions_valid);
    const int lifecycle_repetitions = repetitions_valid
        ? qBound(1, requested_repetitions, 50) : 3;
    QTemporaryDir temporary_directory;
    if (!temporary_directory.isValid())
    {
        std::cerr << "Failed to create temporary cache directory\n";
        return 1;
    }

    Server::Config config;
    config.port = 0;
    config.cache_directory = temporary_directory.path();
    config.terrain_cache_directory = temporary_directory.path() + "/terrain";
    config.map_remote_fetch_enabled = false;
    config.terrain_remote_fetch_enabled = false;
    config.maximum_terrain_workers = 1;
    config.maximum_terrain_jobs = 1;
    config.maximum_pending_requests = 6;
    Server server(config);
    if (!server.start())
    {
        std::cerr << "Failed to start test server\n";
        return 1;
    }

    // Successful native HTTP windows carry a self-describing header and
    // unmodified source floats. Use a temporary cached source, then remove it
    // before the existing offline admission/lifecycle tests.
    {
        const QString path = QDir(config.terrain_cache_directory).filePath(
            QStringLiteral("providers/copernicus/glo30/Copernicus_DSM_COG_10_N50_00_E008_00_DEM.tif"));
        if (!QDir().mkpath(QFileInfo(path).absolutePath()))
            return 1;
        TIFF *tiff = TIFFOpen(QFile::encodeName(path).constData(), "w");
        if (!tiff)
            return 1;
        TIFFSetField(tiff, TIFFTAG_IMAGEWIDTH, 128);
        TIFFSetField(tiff, TIFFTAG_IMAGELENGTH, 128);
        TIFFSetField(tiff, TIFFTAG_SAMPLESPERPIXEL, 1);
        TIFFSetField(tiff, TIFFTAG_BITSPERSAMPLE, 32);
        TIFFSetField(tiff, TIFFTAG_SAMPLEFORMAT, SAMPLEFORMAT_IEEEFP);
        TIFFSetField(tiff, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
        TIFFSetField(tiff, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_MINISBLACK);
        TIFFSetField(tiff, TIFFTAG_ROWSPERSTRIP, 1);
        bool wrote = true;
        for (int row = 0; row < 128; ++row)
        {
            float samples[128];
            for (int col = 0; col < 128; ++col)
                samples[col] = 100.0f + row * 2.0f + col * 0.5f;
            wrote = wrote && TIFFWriteScanline(tiff, samples, row, 0) >= 0;
        }
        TIFFClose(tiff);
        if (!wrote)
            return 1;
        QNetworkAccessManager client;
        const QUrl native_url(QStringLiteral(
            "http://127.0.0.1:%1/terrain/v1/native/grid?dataset=copernicus-glo30&"
            "west=8.249&south=50.749&east=8.251&north=50.751")
            .arg(TerrainSingleFlightTestAccess::port(server)));
        QNetworkReply *reply = client.get(QNetworkRequest(native_url));
        QElapsedTimer timeout;
        timeout.start();
        while (!reply->isFinished() && timeout.elapsed() < 5000)
        {
            app.processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(1);
        }
        const QByteArray body = reply->readAll();
        const quint32 header_size = body.size() >= 4 ? qFromLittleEndian<quint32>(body.constData()) : 0;
        if (!reply->isFinished() ||
            reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200 ||
            !reply->header(QNetworkRequest::ContentTypeHeader).toString().startsWith(
                QStringLiteral("application/vnd.aowis.native-dem-v1")) ||
            header_size == 0 || header_size > 4096 ||
            body.size() != qsizetype(header_size) + 8)
        {
            std::cerr << "Native grid HTTP framing failed\n";
            return 1;
        }
        const QJsonObject metadata = QJsonDocument::fromJson(body.mid(4, header_size)).object();
        const quint32 bits = qFromLittleEndian<quint32>(body.constData() + 4 + header_size);
        float value = 0.0f;
        std::memcpy(&value, &bits, sizeof(value));
        if (metadata.value(QStringLiteral("columns")).toInt() != 1 ||
            metadata.value(QStringLiteral("rows")).toInt() != 1 ||
            metadata.value(QStringLiteral("first_longitude_deg")).toDouble() != 8.25 ||
            metadata.value(QStringLiteral("first_latitude_deg")).toDouble() != 50.75 ||
            metadata.value(QStringLiteral("step_lon_deg")).toDouble() != 1.0 / 128.0 ||
            metadata.value(QStringLiteral("step_lat_deg")).toDouble() != 1.0 / 128.0 ||
            metadata.value(QStringLiteral("vertical_datum")).toString() != QStringLiteral("egm2008") ||
            value != 180.0f || !QFile::remove(path))
        {
            std::cerr << "Native grid HTTP metadata or sample value incorrect\n";
            return 1;
        }
        reply->deleteLater();
    }

    if (TerrainSingleFlightTestAccess::remoteWorkerLimit(server) != 1)
    {
        std::cerr << "Remote worker limit must respect the shared job admission cap\n";
        return 1;
    }

    QSemaphore worker_entered;
    QSemaphore release_worker;
    TerrainSingleFlightTestAccess::blockWorker(server, worker_entered, release_worker);
    if (!worker_entered.tryAcquire(1, 3000))
    {
        release_worker.release();
        std::cerr << "Failed to occupy terrain worker\n";
        return 1;
    }

    constexpr int request_count = 6;
    QNetworkAccessManager network;
    QList<QNetworkReply *> replies;
    const QUrl url(QStringLiteral("http://127.0.0.1:%1/terrain/v2/copernicus-glo30/5/11/12.aowterrain")
                       .arg(TerrainSingleFlightTestAccess::port(server)));
    for (int index = 0; index < request_count; ++index)
        replies.append(network.get(QNetworkRequest(url)));

    QElapsedTimer timer;
    timer.start();
    while (TerrainSingleFlightTestAccess::waiterCount(server) != request_count &&
           timer.elapsed() < 5000)
    {
        app.processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(1);
    }

    const bool deduplicated =
        TerrainSingleFlightTestAccess::waiterCount(server) == request_count &&
        TerrainSingleFlightTestAccess::uniqueJobCount(server) == 1 &&
        TerrainSingleFlightTestAccess::admittedJobs(server) == 1;

    // The shared job has six HTTP waiters, but only one admission slot.
    // A seventh identical request and a new unique tile must both be
    // rejected immediately while the worker remains occupied.
    // Use a separate connection pool for overload probes. The first manager
    // already has six outstanding responses and may queue further requests
    // locally instead of sending them to the server.
    QNetworkAccessManager overload_network;
    QNetworkReply *excess_waiter = overload_network.get(QNetworkRequest(url));
    const QUrl other_url(QStringLiteral(
        "http://127.0.0.1:%1/terrain/v2/copernicus-glo30/5/11/13.aowterrain")
        .arg(TerrainSingleFlightTestAccess::port(server)));
    QNetworkReply *excess_job = overload_network.get(QNetworkRequest(other_url));
    timer.restart();
    while ((!excess_waiter->isFinished() || !excess_job->isFinished()) &&
           timer.elapsed() < 5000)
    {
        app.processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(1);
    }
    const bool overload_rejected =
        excess_waiter->isFinished() && excess_job->isFinished() &&
        excess_waiter->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 503 &&
        excess_job->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 503 &&
        TerrainSingleFlightTestAccess::waiterCount(server) == request_count &&
        TerrainSingleFlightTestAccess::uniqueJobCount(server) == 1 &&
        TerrainSingleFlightTestAccess::admittedJobs(server) == 1;
    excess_waiter->deleteLater();
    excess_job->deleteLater();

    // Always release the blocked worker before destroying the server.
    release_worker.release();
    timer.restart();
    bool all_finished = false;
    while (timer.elapsed() < 5000)
    {
        app.processEvents(QEventLoop::AllEvents, 20);
        all_finished = true;
        for (QNetworkReply *reply : std::as_const(replies))
            all_finished = all_finished && reply->isFinished();
        if (all_finished)
            break;
        QThread::msleep(1);
    }

    bool response_ok = all_finished;
    for (QNetworkReply *reply : std::as_const(replies))
    {
        // Offline tiles are absent; all waiters must receive the same 404 result.
        response_ok = response_ok &&
            reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 404;
        reply->deleteLater();
    }

    // Once the first flight has completed, capacity must be reusable. A
    // rejected request must not leave a stuck registry entry or admission
    // reservation that prevents later unique tiles from being processed.
    const bool first_flight_cleared =
        TerrainSingleFlightTestAccess::waiterCount(server) == 0 &&
        TerrainSingleFlightTestAccess::uniqueJobCount(server) == 0 &&
        TerrainSingleFlightTestAccess::admittedJobs(server) == 0;

    QNetworkAccessManager recovery_network;
    QNetworkReply *recovery_reply = recovery_network.get(QNetworkRequest(other_url));
    timer.restart();
    while (!recovery_reply->isFinished() && timer.elapsed() < 5000)
    {
        app.processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(1);
    }
    const bool recovered = recovery_reply->isFinished() &&
        recovery_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 404 &&
        TerrainSingleFlightTestAccess::waiterCount(server) == 0 &&
        TerrainSingleFlightTestAccess::uniqueJobCount(server) == 0 &&
        TerrainSingleFlightTestAccess::admittedJobs(server) == 0;
    recovery_reply->deleteLater();

    if (!deduplicated || !overload_rejected || !response_ok ||
        !first_flight_cleared || !recovered)
    {
        std::cerr << "Terrain tile single-flight HTTP regression failed: "
                  << "deduplicated=" << deduplicated
                  << " overload_rejected=" << overload_rejected
                  << " all_finished=" << all_finished
                  << " valid_responses=" << response_ok
                  << " first_flight_cleared=" << first_flight_cleared
                  << " recovered=" << recovered << '\n';
        return 1;
    }
    // Socket ownership regression: disconnecting one HTTP client must reclaim
    // its pending response slot while keeping the shared computation alive for
    // other clients. A late arrival must join that same in-flight job.
    // Repeat across tile, elevation and grid because they have separate
    // single-flight registries but share one pending-response admission cap.
    const QList<QPair<QString, QUrl>> disconnect_cases = {
        { QStringLiteral("tile"), url },
        { QStringLiteral("elevation"), QUrl(QStringLiteral(
            "http://127.0.0.1:%1/terrain/v1/elevation?latitude=50&longitude=9")
            .arg(TerrainSingleFlightTestAccess::port(server))) },
        { QStringLiteral("grid"), QUrl(QStringLiteral(
            "http://127.0.0.1:%1/terrain/v1/analysis/grid?dataset=copernicus-glo30&"
            "west=10&south=48&east=10.1&north=48.1&columns=2&rows=2")
            .arg(TerrainSingleFlightTestAccess::port(server))) }
    };
    for (int repetition = 0; repetition < lifecycle_repetitions; ++repetition)
    {
        for (const QPair<QString, QUrl> &test_case : disconnect_cases)
        {
            QSemaphore disconnected_worker_entered;
            QSemaphore disconnected_worker_release;
            TerrainSingleFlightTestAccess::blockWorker(
                server, disconnected_worker_entered, disconnected_worker_release);
            if (!disconnected_worker_entered.tryAcquire(1, 3000))
            {
                disconnected_worker_release.release();
                std::cerr << "Failed to occupy worker for disconnect regression\n";
                return 1;
            }

            QTcpSocket disconnected_socket;
            disconnected_socket.connectToHost(QHostAddress::LocalHost,
                                               TerrainSingleFlightTestAccess::port(server));
            const bool socket_connected = disconnected_socket.waitForConnected(3000);
            if (socket_connected)
            {
                const QByteArray target = test_case.second.toEncoded(QUrl::RemoveScheme |
                    QUrl::RemoveAuthority);
                disconnected_socket.write("GET " + target +
                    " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\n\r\n");
                disconnected_socket.flush();
            }
            QNetworkAccessManager surviving_network;
            QNetworkReply *survivor = surviving_network.get(QNetworkRequest(test_case.second));
            timer.restart();
            while (TerrainSingleFlightTestAccess::waiterCount(server) != 2 &&
                   timer.elapsed() < 5000)
            {
                app.processEvents(QEventLoop::AllEvents, 20);
                QThread::msleep(1);
            }
            const bool two_waiters = socket_connected &&
                TerrainSingleFlightTestAccess::waiterCount(server) == 2 &&
                TerrainSingleFlightTestAccess::admittedJobs(server) == 1;
            disconnected_socket.abort();
            timer.restart();
            while (TerrainSingleFlightTestAccess::waiterCount(server) != 1 &&
                   timer.elapsed() < 5000)
            {
                app.processEvents(QEventLoop::AllEvents, 20);
                QThread::msleep(1);
            }
            const bool abandoned_one =
                TerrainSingleFlightTestAccess::waiterCount(server) == 1 &&
                TerrainSingleFlightTestAccess::admittedJobs(server) == 1;

            QNetworkAccessManager joining_network;
            QNetworkReply *joiner = joining_network.get(QNetworkRequest(test_case.second));
            timer.restart();
            while (TerrainSingleFlightTestAccess::waiterCount(server) != 2 &&
                   timer.elapsed() < 5000)
            {
                app.processEvents(QEventLoop::AllEvents, 20);
                QThread::msleep(1);
            }
            const bool joined_existing =
                TerrainSingleFlightTestAccess::waiterCount(server) == 2 &&
                TerrainSingleFlightTestAccess::admittedJobs(server) == 1;
            disconnected_worker_release.release();
            timer.restart();
            while ((!survivor->isFinished() || !joiner->isFinished()) &&
                   timer.elapsed() < 5000)
            {
                app.processEvents(QEventLoop::AllEvents, 20);
                QThread::msleep(1);
            }
            const bool delivered = survivor->isFinished() && joiner->isFinished() &&
                survivor->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 404 &&
                joiner->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 404 &&
                TerrainSingleFlightTestAccess::waiterCount(server) == 0 &&
                TerrainSingleFlightTestAccess::admittedJobs(server) == 0 &&
                TerrainSingleFlightTestAccess::cancellationCount(server) == 0 &&
                TerrainSingleFlightTestAccess::trackedWaiterCount(server) == 0;
            survivor->deleteLater();
            joiner->deleteLater();
            if (!two_waiters || !abandoned_one || !joined_existing || !delivered)
            {
                std::cerr << "Terrain client-disconnect regression failed for "
                          << test_case.first.toStdString()
                          << " two_waiters=" << two_waiters
                          << " abandoned_one=" << abandoned_one
                          << " joined_existing=" << joined_existing
                          << " delivered=" << delivered
                          << " cycle=" << repetition << '\n';
                return 1;
            }
        }
    }

    // The final disconnect cancels its job. A new request for the same key
    // must start an independent flight; completion from the canceled flight
    // cannot steal the new client's promise or admission reservation.
    {
        Server::Config orphan_config = config;
        orphan_config.maximum_terrain_jobs = 2;
        orphan_config.maximum_pending_requests = 4;
        orphan_config.cache_directory = temporary_directory.path() + "/orphan";
        orphan_config.terrain_cache_directory = orphan_config.cache_directory + "/terrain";
        Server orphan_server(orphan_config);
        if (!orphan_server.start())
            return 1;
        const QUrl orphan_url(QStringLiteral(
            "http://127.0.0.1:%1/terrain/v2/copernicus-glo30/5/11/12.aowterrain")
            .arg(TerrainSingleFlightTestAccess::port(orphan_server)));
        // Reuse the same server and flight key to expose stale callback and
        // admission-accounting errors across repeated disconnect/rejoin waves.
        for (int repetition = 0; repetition < lifecycle_repetitions; ++repetition)
        {
            QSemaphore orphan_worker_entered;
            QSemaphore orphan_worker_release;
            TerrainSingleFlightTestAccess::blockWorker(
                orphan_server, orphan_worker_entered, orphan_worker_release);
            if (!orphan_worker_entered.tryAcquire(1, 3000))
            {
                orphan_worker_release.release();
                std::cerr << "Failed to occupy worker for orphan regression\n";
                return 1;
            }
            QTcpSocket abandoned_socket;
            abandoned_socket.connectToHost(QHostAddress::LocalHost,
                                           TerrainSingleFlightTestAccess::port(orphan_server));
            const bool connected = abandoned_socket.waitForConnected(3000);
            if (connected)
            {
                abandoned_socket.write(
                    "GET /terrain/v2/copernicus-glo30/5/11/12.aowterrain HTTP/1.1\r\n"
                    "Host: 127.0.0.1\r\n\r\n");
                abandoned_socket.flush();
            }
            timer.restart();
            while (TerrainSingleFlightTestAccess::waiterCount(orphan_server) != 1 &&
                   timer.elapsed() < 5000)
            {
                app.processEvents(QEventLoop::AllEvents, 20);
                QThread::msleep(1);
            }
            const bool accepted = connected &&
                TerrainSingleFlightTestAccess::waiterCount(orphan_server) == 1;
            abandoned_socket.abort();
            timer.restart();
            while (TerrainSingleFlightTestAccess::waiterCount(orphan_server) != 0 &&
                   timer.elapsed() < 5000)
            {
                app.processEvents(QEventLoop::AllEvents, 20);
                QThread::msleep(1);
            }
            const bool orphan_canceled =
                TerrainSingleFlightTestAccess::waiterCount(orphan_server) == 0 &&
                TerrainSingleFlightTestAccess::uniqueJobCount(orphan_server) == 0 &&
                TerrainSingleFlightTestAccess::admittedJobs(orphan_server) == 1;
            QNetworkAccessManager late_network;
            QNetworkReply *late_reply = late_network.get(QNetworkRequest(orphan_url));
            timer.restart();
            while (TerrainSingleFlightTestAccess::waiterCount(orphan_server) != 1 &&
                   timer.elapsed() < 5000)
            {
                app.processEvents(QEventLoop::AllEvents, 20);
                QThread::msleep(1);
            }
            const bool replacement_started =
                TerrainSingleFlightTestAccess::waiterCount(orphan_server) == 1 &&
                TerrainSingleFlightTestAccess::uniqueJobCount(orphan_server) == 1 &&
                TerrainSingleFlightTestAccess::admittedJobs(orphan_server) == 2;
            orphan_worker_release.release();
            timer.restart();
            while ((!late_reply->isFinished() ||
                    TerrainSingleFlightTestAccess::admittedJobs(orphan_server) != 0 ||
                    TerrainSingleFlightTestAccess::cancellationCount(orphan_server) != 0 ||
                    TerrainSingleFlightTestAccess::trackedWaiterCount(orphan_server) != 0) &&
                   timer.elapsed() < 5000)
            {
                app.processEvents(QEventLoop::AllEvents, 20);
                QThread::msleep(1);
            }
            const bool completed = late_reply->isFinished() &&
                late_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 404 &&
                TerrainSingleFlightTestAccess::waiterCount(orphan_server) == 0 &&
                TerrainSingleFlightTestAccess::uniqueJobCount(orphan_server) == 0 &&
                TerrainSingleFlightTestAccess::admittedJobs(orphan_server) == 0 &&
                TerrainSingleFlightTestAccess::cancellationCount(orphan_server) == 0 &&
                TerrainSingleFlightTestAccess::trackedWaiterCount(orphan_server) == 0;
            late_reply->deleteLater();
            if (!accepted || !orphan_canceled || !replacement_started || !completed)
            {
                std::cerr << "Terrain orphan cancellation/replacement regression failed: "
                          << "accepted=" << accepted
                          << " orphan_canceled=" << orphan_canceled
                          << " replacement_started=" << replacement_started
                          << " completed=" << completed
                          << " cycle=" << repetition << '\n';
                return 1;
            }
        }
    }

    // Selective remote cancellation: disconnecting one orphaned HTTP flight
    // must abort its stalled Copernicus transfer without canceling the second
    // independent flight. Both upstream sockets must eventually close and all
    // admissions must be returned, without deleting the server.
    for (int repetition = 0; repetition < lifecycle_repetitions; ++repetition)
    {
        QTemporaryDir live_cache;
        if (!live_cache.isValid())
            return 1;
        std::promise<quint16> listen_promise;
        std::future<quint16> listen_future = listen_promise.get_future();
        std::atomic<int> upstream_responded{0};
        std::atomic<int> upstream_disconnected{0};
        std::thread upstream([&]()
        {
            QTcpServer listener;
            if (!listener.listen(QHostAddress::LocalHost, 0))
            {
                listen_promise.set_value(0);
                return;
            }
            listen_promise.set_value(listener.serverPort());
            QList<QTcpSocket *> sockets;
            QHash<QTcpSocket *, QByteArray> request_headers;
            QSet<QTcpSocket *> replied;
            QSet<QTcpSocket *> closed;
            QElapsedTimer deadline;
            deadline.start();
            while (deadline.elapsed() < 9000 && closed.size() < 2)
            {
                if (listener.waitForNewConnection(5))
                {
                    while (listener.hasPendingConnections())
                    {
                        QTcpSocket *socket = listener.nextPendingConnection();
                        sockets.append(socket);
                        request_headers.insert(socket, QByteArray());
                    }
                }
                for (QTcpSocket *socket : sockets)
                {
                    if (closed.contains(socket))
                        continue;
                    if (socket->state() == QAbstractSocket::UnconnectedState)
                    {
                        closed.insert(socket);
                        upstream_disconnected.fetch_add(1);
                        continue;
                    }
                    if (!replied.contains(socket))
                    {
                        if (socket->bytesAvailable() == 0)
                            socket->waitForReadyRead(1);
                        request_headers[socket] += socket->readAll();
                        if (request_headers[socket].contains("\r\n\r\n"))
                        {
                            socket->write("HTTP/1.1 200 OK\r\nContent-Length: 1000\r\n"
                                          "ETag: \"stalled\"\r\nConnection: close\r\n\r\n"
                                          "partial-data");
                            socket->flush();
                            replied.insert(socket);
                            upstream_responded.fetch_add(1);
                        }
                    }
                    else
                    {
                        socket->waitForDisconnected(5);
                        if (socket->state() == QAbstractSocket::UnconnectedState)
                        {
                            closed.insert(socket);
                            upstream_disconnected.fetch_add(1);
                        }
                    }
                }
            }
            for (QTcpSocket *socket : sockets)
            {
                socket->abort();
                delete socket;
            }
        });
        const quint16 upstream_port = listen_future.get();
        if (upstream_port == 0)
        {
            upstream.join();
            return 1;
        }
        Server::Config live_config;
        live_config.port = 0;
        live_config.cache_directory = live_cache.path();
        live_config.terrain_cache_directory = live_cache.path() + "/terrain";
        live_config.map_remote_fetch_enabled = false;
        live_config.terrain_remote_fetch_enabled = true;
        live_config.maximum_terrain_workers = 1;
        live_config.maximum_terrain_remote_workers = 2;
        live_config.maximum_terrain_jobs = 4;
        live_config.terrain_integration_source_url = QUrl(
            QStringLiteral("http://127.0.0.1:%1/source.tif").arg(upstream_port));
        Server live_server(live_config);
        const bool started = live_server.start();
        QTcpSocket first;
        QTcpSocket second;
        if (started)
        {
            first.connectToHost(QHostAddress::LocalHost,
                                TerrainSingleFlightTestAccess::port(live_server));
            second.connectToHost(QHostAddress::LocalHost,
                                 TerrainSingleFlightTestAccess::port(live_server));
            if (first.waitForConnected(3000))
            {
                first.write("GET /terrain/v2/copernicus-glo30/8/101/100.aowterrain HTTP/1.1\r\n"
                            "Host: 127.0.0.1\r\n\r\n");
                first.flush();
            }
            if (second.waitForConnected(3000))
            {
                second.write("GET /terrain/v2/copernicus-glo30/8/160/100.aowterrain HTTP/1.1\r\n"
                             "Host: 127.0.0.1\r\n\r\n");
                second.flush();
            }
        }
        timer.restart();
        while (upstream_responded.load() < 2 && timer.elapsed() < 5000)
        {
            app.processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(1);
        }
        const bool both_active = started && upstream_responded.load() == 2 &&
            TerrainSingleFlightTestAccess::waiterCount(live_server) == 2 &&
            TerrainSingleFlightTestAccess::remoteAdmittedJobs(live_server) == 2;
        // Alternate the abandoned source to catch cancellation that is
        // accidentally tied to arrival order rather than flight identity.
        QTcpSocket *abandoned = repetition % 2 == 0 ? &first : &second;
        QTcpSocket *survivor = repetition % 2 == 0 ? &second : &first;
        abandoned->abort();
        // The upstream TCP disconnect can be observed before the aborted
        // acquisition worker has finished and returned its remote admission.
        // Wait for the complete cancellation state, not just socket closure.
        // An unexpected disconnect of the surviving source is still a failure.
        timer.restart();
        while (timer.elapsed() < 5000 &&
               (upstream_disconnected.load() != 1 ||
                TerrainSingleFlightTestAccess::waiterCount(live_server) != 1 ||
                TerrainSingleFlightTestAccess::uniqueJobCount(live_server) != 1 ||
                TerrainSingleFlightTestAccess::remoteAdmittedJobs(live_server) != 1))
        {
            app.processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(1);
        }
        const int selective_disconnected = upstream_disconnected.load();
        const int selective_waiters = TerrainSingleFlightTestAccess::waiterCount(live_server);
        const int selective_jobs = TerrainSingleFlightTestAccess::uniqueJobCount(live_server);
        const int selective_remote_jobs =
            TerrainSingleFlightTestAccess::remoteAdmittedJobs(live_server);
        const bool selective = selective_disconnected == 1 &&
            selective_waiters == 1 && selective_jobs == 1 &&
            selective_remote_jobs == 1;
        survivor->abort();
        timer.restart();
        while ((upstream_disconnected.load() < 2 ||
                TerrainSingleFlightTestAccess::admittedJobs(live_server) != 0 ||
                TerrainSingleFlightTestAccess::remoteAdmittedJobs(live_server) != 0 ||
                TerrainSingleFlightTestAccess::cancellationCount(live_server) != 0 ||
                TerrainSingleFlightTestAccess::trackedWaiterCount(live_server) != 0) &&
               timer.elapsed() < 5000)
        {
            app.processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(1);
        }
        const bool cleaned = upstream_disconnected.load() == 2 &&
            TerrainSingleFlightTestAccess::waiterCount(live_server) == 0 &&
            TerrainSingleFlightTestAccess::uniqueJobCount(live_server) == 0 &&
            TerrainSingleFlightTestAccess::admittedJobs(live_server) == 0 &&
            TerrainSingleFlightTestAccess::remoteAdmittedJobs(live_server) == 0 &&
            TerrainSingleFlightTestAccess::cancellationCount(live_server) == 0 &&
            TerrainSingleFlightTestAccess::trackedWaiterCount(live_server) == 0;
        upstream.join();
        if (!both_active || !selective || !cleaned)
        {
            std::cerr << "Selective upstream orphan cancellation regression failed: "
                      << "both_active=" << both_active
                      << " selective=" << selective
                      << " selective_disconnected=" << selective_disconnected
                      << " selective_waiters=" << selective_waiters
                      << " selective_jobs=" << selective_jobs
                      << " selective_remote_jobs=" << selective_remote_jobs
                      << " cleaned=" << cleaned
                      << " upstream=" << upstream_responded.load()
                      << " disconnected=" << upstream_disconnected.load()
                      << " cycle=" << repetition << '\n';
            return 1;
        }
    }

    // A second wave verifies that elevation requests share the same bounded
    // admission and response budgets as tile requests.
    QSemaphore elevation_entered;
    QSemaphore elevation_release;
    TerrainSingleFlightTestAccess::blockWorker(server, elevation_entered, elevation_release);
    if (!elevation_entered.tryAcquire(1, 3000))
    {
        elevation_release.release();
        std::cerr << "Failed to occupy elevation worker\n";
        return 1;
    }

    QNetworkAccessManager elevation_network;
    QList<QNetworkReply *> elevation_replies;
    const QUrl elevation_url(QStringLiteral(
        "http://127.0.0.1:%1/terrain/v1/elevation?latitude=50&longitude=9")
        .arg(TerrainSingleFlightTestAccess::port(server)));
    for (int index = 0; index < request_count; ++index)
        elevation_replies.append(elevation_network.get(QNetworkRequest(elevation_url)));
    timer.restart();
    while (TerrainSingleFlightTestAccess::waiterCount(server) != request_count &&
           timer.elapsed() < 5000)
    {
        app.processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(1);
    }
    const bool elevation_deduplicated =
        TerrainSingleFlightTestAccess::waiterCount(server) == request_count &&
        TerrainSingleFlightTestAccess::elevationJobs(server) == 1 &&
        TerrainSingleFlightTestAccess::admittedJobs(server) == 1;

    QNetworkAccessManager elevation_overload_network;
    QNetworkReply *elevation_excess =
        elevation_overload_network.get(QNetworkRequest(elevation_url));
    timer.restart();
    while (!elevation_excess->isFinished() && timer.elapsed() < 5000)
    {
        app.processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(1);
    }
    const bool elevation_overload = elevation_excess->isFinished() &&
        elevation_excess->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 503;
    elevation_excess->deleteLater();
    elevation_release.release();

    timer.restart();
    bool elevation_finished = false;
    while (timer.elapsed() < 5000)
    {
        app.processEvents(QEventLoop::AllEvents, 20);
        elevation_finished = true;
        for (QNetworkReply *reply : std::as_const(elevation_replies))
            elevation_finished = elevation_finished && reply->isFinished();
        if (elevation_finished)
            break;
        QThread::msleep(1);
    }
    bool elevation_responses = elevation_finished;
    for (QNetworkReply *reply : std::as_const(elevation_replies))
    {
        elevation_responses = elevation_responses &&
            reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 404;
        reply->deleteLater();
    }
    const bool elevation_cleared =
        TerrainSingleFlightTestAccess::waiterCount(server) == 0 &&
        TerrainSingleFlightTestAccess::elevationJobs(server) == 0 &&
        TerrainSingleFlightTestAccess::admittedJobs(server) == 0;
    if (!elevation_deduplicated || !elevation_overload ||
        !elevation_responses || !elevation_cleared)
    {
        std::cerr << "Terrain elevation single-flight regression failed: "
                  << "deduplicated=" << elevation_deduplicated
                  << " overload=" << elevation_overload
                  << " responses=" << elevation_responses
                  << " cleared=" << elevation_cleared << '\n';
        return 1;
    }
    // Third wave: grid requests also use single-flight, admission, and the
    // same global pending-response budget. Equivalent numeric query strings
    // must map to one computation.
    QSemaphore grid_entered;
    QSemaphore grid_release;
    TerrainSingleFlightTestAccess::blockWorker(server, grid_entered, grid_release);
    if (!grid_entered.tryAcquire(1, 3000))
    {
        grid_release.release();
        std::cerr << "Failed to occupy grid worker\n";
        return 1;
    }

    QNetworkAccessManager grid_network;
    QList<QNetworkReply *> grid_replies;
    const QString grid_path = QStringLiteral(
        "/terrain/v1/analysis/grid?west=8&south=49&east=10&north=51&columns=8&rows=8");
    const QUrl grid_url(QStringLiteral("http://127.0.0.1:%1%2")
        .arg(TerrainSingleFlightTestAccess::port(server)).arg(grid_path));
    const QUrl equivalent_url(QStringLiteral(
        "http://127.0.0.1:%1/terrain/v1/analysis/grid?west=8.0&south=49.0&east=10.0&north=51.0&columns=08&rows=08")
        .arg(TerrainSingleFlightTestAccess::port(server)));
    for (int index = 0; index < request_count; ++index)
        grid_replies.append(grid_network.get(QNetworkRequest(
            index == request_count - 1 ? equivalent_url : grid_url)));
    timer.restart();
    while (TerrainSingleFlightTestAccess::waiterCount(server) != request_count &&
           timer.elapsed() < 5000)
    {
        app.processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(1);
    }
    const bool grid_deduplicated =
        TerrainSingleFlightTestAccess::waiterCount(server) == request_count &&
        TerrainSingleFlightTestAccess::gridJobs(server) == 1 &&
        TerrainSingleFlightTestAccess::admittedJobs(server) == 1 &&
        TerrainSingleFlightTestAccess::gridReservedBytes(server) ==
            8ULL * 8 * 2 * sizeof(float);

    QNetworkAccessManager grid_overload_network;
    QNetworkReply *grid_excess = grid_overload_network.get(QNetworkRequest(grid_url));
    timer.restart();
    while (!grid_excess->isFinished() && timer.elapsed() < 5000)
    {
        app.processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(1);
    }
    const bool grid_overload = grid_excess->isFinished() &&
        grid_excess->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 503;
    grid_excess->deleteLater();
    grid_release.release();

    timer.restart();
    bool grid_finished = false;
    while (timer.elapsed() < 5000)
    {
        app.processEvents(QEventLoop::AllEvents, 20);
        grid_finished = true;
        for (QNetworkReply *reply : std::as_const(grid_replies))
            grid_finished = grid_finished && reply->isFinished();
        if (grid_finished)
            break;
        QThread::msleep(1);
    }
    bool grid_responses = grid_finished;
    for (QNetworkReply *reply : std::as_const(grid_replies))
    {
        // Offline-only test data produces not-found, shared by all waiters.
        grid_responses = grid_responses &&
            reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 404;
        reply->deleteLater();
    }
    const bool grid_cleared =
        TerrainSingleFlightTestAccess::waiterCount(server) == 0 &&
        TerrainSingleFlightTestAccess::gridJobs(server) == 0 &&
        TerrainSingleFlightTestAccess::admittedJobs(server) == 0 &&
        TerrainSingleFlightTestAccess::gridReservedBytes(server) == 0;
    if (!grid_deduplicated || !grid_overload || !grid_responses || !grid_cleared)
    {
        std::cerr << "Terrain grid single-flight regression failed: "
                  << "deduplicated=" << grid_deduplicated
                  << " overload=" << grid_overload
                  << " responses=" << grid_responses
                  << " cleared=" << grid_cleared << '\n';
        return 1;
    }
    // Remote worker starvation must not delay an already-normalized tile.
    // Exercise the real HTTP route with remote fetching enabled and both
    // remote-capable threads occupied; no upstream server is involved.
    {
        QTemporaryDir isolated_cache;
        if (!isolated_cache.isValid())
        {
            std::cerr << "Failed to create isolation test cache\n";
            return 1;
        }

        Server::Config isolation_config;
        isolation_config.port = 0;
        isolation_config.cache_directory = isolated_cache.path();
        isolation_config.terrain_cache_directory = isolated_cache.path() + "/terrain";
        isolation_config.map_remote_fetch_enabled = false;
        isolation_config.terrain_remote_fetch_enabled = true;
        // Even a broken admission policy must not contact a third-party server.
        isolation_config.terrain_integration_source_url = QUrl(QStringLiteral("http://127.0.0.1:1"));
        isolation_config.maximum_terrain_workers = 1;
        isolation_config.maximum_terrain_jobs = 4;
        isolation_config.maximum_terrain_remote_workers = 2;
        isolation_config.maximum_pending_requests = 6;
        Server isolated_server(isolation_config);
        if (!isolated_server.start())
        {
            std::cerr << "Failed to start isolation test server\n";
            return 1;
        }

        Aowis::Map::TerrainTile cached_tile;
        cached_tile.dataset = QStringLiteral("copernicus-glo30");
        // Zooms 0–7 belong to the local global overview, not remote acquisition.
        cached_tile.address.zoom = 8;
        cached_tile.address.x = 133;
        cached_tile.address.y = 90;
        cached_tile.nominal_resolution_m = 30.0;
        cached_tile.vertical_datum = Aowis::Map::TerrainVerticalDatum::Egm96;
        cached_tile.elevations_m.fill(42.0f, Aowis::Map::TerrainTileSampleCount);
        QString encoding_error;
        const QByteArray encoded = Aowis::Map::encodeTerrainTile(cached_tile, &encoding_error);
        const QString path = TerrainSingleFlightTestAccess::normalizedTilePath(isolated_server,
            cached_tile.dataset, cached_tile.address);
        if (encoded.isEmpty() || !QDir().mkpath(QFileInfo(path).absolutePath()))
        {
            std::cerr << "Failed to prepare cached test tile\n";
            return 1;
        }
        QSaveFile output(path);
        if (!output.open(QIODevice::WriteOnly) ||
            output.write(encoded) != encoded.size() || !output.commit())
        {
            std::cerr << "Failed to save cached test tile\n";
            return 1;
        }

        QSemaphore remote_entered;
        QSemaphore remote_release;
        TerrainSingleFlightTestAccess::blockRemoteWorker(
            isolated_server, remote_entered, remote_release);
        TerrainSingleFlightTestAccess::blockRemoteWorker(
            isolated_server, remote_entered, remote_release);
        if (!remote_entered.tryAcquire(2, 3000))
        {
            remote_release.release(2);
            std::cerr << "Failed to occupy both remote workers\n";
            return 1;
        }

        // Fill only the remote admission allowance. The cached tile must
        // still enter through the shared admission budget and finish on the
        // local pool, while a new remote miss must get HTTP 503 immediately.
        const bool first_remote_slot =
            TerrainSingleFlightTestAccess::reserveRemoteJob(isolated_server);
        const bool second_remote_slot = first_remote_slot &&
            TerrainSingleFlightTestAccess::reserveRemoteJob(isolated_server);
        if (!second_remote_slot)
        {
            if (first_remote_slot)
                TerrainSingleFlightTestAccess::releaseRemoteJob(isolated_server);
            remote_release.release(2);
            std::cerr << "Failed to reserve remote admission slots\n";
            return 1;
        }

        QNetworkAccessManager remote_probe_network;
        const QUrl remote_url(QStringLiteral(
            "http://127.0.0.1:%1/terrain/v2/copernicus-glo30/8/133/91.aowterrain")
            .arg(TerrainSingleFlightTestAccess::port(isolated_server)));
        QNetworkReply *remote_reply =
            remote_probe_network.get(QNetworkRequest(remote_url));
        timer.restart();
        while (!remote_reply->isFinished() && timer.elapsed() < 3000)
        {
            app.processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(1);
        }
        const int remote_status = remote_reply->isFinished()
            ? remote_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() : 0;
        const bool remote_rejected = remote_status == 503;
        remote_reply->deleteLater();

        QNetworkAccessManager isolation_network;
        const QUrl cached_url(QStringLiteral(
            "http://127.0.0.1:%1/terrain/v2/copernicus-glo30/8/133/90.aowterrain")
            .arg(TerrainSingleFlightTestAccess::port(isolated_server)));
        QNetworkReply *cached_reply = isolation_network.get(QNetworkRequest(cached_url));
        timer.restart();
        while (!cached_reply->isFinished() && timer.elapsed() < 3000)
        {
            app.processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(1);
        }
        const bool isolation_passed = cached_reply->isFinished() &&
            cached_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200 &&
            cached_reply->readAll() == encoded;
        // With no overview installed and no upstream MAP, a coarse miss is
        // local-only. It must return not-found, not a remote overload error.
        const QUrl coarse_url(QStringLiteral(
            "http://127.0.0.1:%1/terrain/v2/copernicus-glo30/5/11/13.aowterrain")
            .arg(TerrainSingleFlightTestAccess::port(isolated_server)));
        QNetworkReply *coarse_reply = isolation_network.get(QNetworkRequest(coarse_url));
        timer.restart();
        while (!coarse_reply->isFinished() && timer.elapsed() < 3000)
        {
            app.processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(1);
        }
        const int coarse_status = coarse_reply->isFinished()
            ? coarse_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() : 0;
        coarse_reply->deleteLater();
        // Always unblock before server destruction, even if the HTTP probe failed.
        remote_release.release(2);
        TerrainSingleFlightTestAccess::releaseRemoteJob(isolated_server);
        TerrainSingleFlightTestAccess::releaseRemoteJob(isolated_server);
        cached_reply->deleteLater();
        if (!isolation_passed || !remote_rejected || coarse_status != 404 ||
            TerrainSingleFlightTestAccess::admittedJobs(isolated_server) != 0)
        {
            std::cerr << "Remote overload did not preserve cached terrain admission: "
                      << "cached=" << isolation_passed
                      << " remote_status=" << remote_status
                      << " coarse_status=" << coarse_status << '\n';
            return 1;
        }
    }
    // Mixed-load HTTP regression: remote acquisition for a tile, an elevation,
    // and an analysis grid can all be pending at once without starving an
    // already-normalized tile. Keep remote workers occupied using semaphores
    // so this test has no upstream dependency or wall-clock download delays.
    {
        QTemporaryDir mixed_cache;
        if (!mixed_cache.isValid())
            return 1;
        Server::Config mixed_config;
        mixed_config.port = 0;
        mixed_config.cache_directory = mixed_cache.path();
        mixed_config.terrain_cache_directory = mixed_cache.path() + "/terrain";
        mixed_config.map_remote_fetch_enabled = false;
        mixed_config.terrain_remote_fetch_enabled = true;
        mixed_config.copernicus_enabled = false;
        mixed_config.maximum_terrain_workers = 1;
        mixed_config.maximum_terrain_remote_workers = 2;
        mixed_config.maximum_terrain_jobs = 8;
        mixed_config.maximum_pending_requests = 12;
        Server mixed_server(mixed_config);
        if (!mixed_server.start())
            return 1;

        Aowis::Map::TerrainTile mixed_tile;
        mixed_tile.dataset = QStringLiteral("copernicus-glo30");
        mixed_tile.address.zoom = 5;
        mixed_tile.address.x = 11;
        mixed_tile.address.y = 12;
        mixed_tile.nominal_resolution_m = 30.0;
        mixed_tile.vertical_datum = Aowis::Map::TerrainVerticalDatum::Egm96;
        mixed_tile.elevations_m.fill(73.0f, Aowis::Map::TerrainTileSampleCount);
        QString mixed_encoding_error;
        const QByteArray mixed_encoded = Aowis::Map::encodeTerrainTile(
            mixed_tile, &mixed_encoding_error);
        const QString mixed_path = TerrainSingleFlightTestAccess::normalizedTilePath(
            mixed_server, mixed_tile.dataset, mixed_tile.address);
        if (mixed_encoded.isEmpty() ||
            !QDir().mkpath(QFileInfo(mixed_path).absolutePath()))
            return 1;
        QSaveFile mixed_output(mixed_path);
        if (!mixed_output.open(QIODevice::WriteOnly) ||
            mixed_output.write(mixed_encoded) != mixed_encoded.size() ||
            !mixed_output.commit())
            return 1;

        QSemaphore remote_entered;
        QSemaphore remote_release;
        TerrainSingleFlightTestAccess::blockRemoteWorker(
            mixed_server, remote_entered, remote_release);
        TerrainSingleFlightTestAccess::blockRemoteWorker(
            mixed_server, remote_entered, remote_release);
        if (!remote_entered.tryAcquire(2, 3000))
        {
            remote_release.release(2);
            std::cerr << "Mixed-load remote workers did not start\n";
            return 1;
        }

        const QString mixed_base = QStringLiteral("http://127.0.0.1:%1")
            .arg(TerrainSingleFlightTestAccess::port(mixed_server));
        QNetworkAccessManager mixed_network;
        QNetworkReply *miss_reply = mixed_network.get(QNetworkRequest(QUrl(
            mixed_base + QStringLiteral("/terrain/v2/copernicus-glo30/5/11/13.aowterrain"))));
        QNetworkReply *elevation_reply = mixed_network.get(QNetworkRequest(QUrl(
            mixed_base + QStringLiteral("/terrain/v1/elevation?latitude=49&longitude=8"))));
        QNetworkReply *grid_reply = mixed_network.get(QNetworkRequest(QUrl(
            mixed_base + QStringLiteral(
                "/terrain/v1/analysis/grid?west=8&south=49&east=9&north=50&columns=2&rows=2"))));

        // Separate clients joining the same three in-flight operations must
        // not consume additional worker admission or create duplicate jobs.
        QNetworkAccessManager duplicate_network;
        QNetworkReply *duplicate_miss = duplicate_network.get(QNetworkRequest(QUrl(
            mixed_base + QStringLiteral("/terrain/v2/copernicus-glo30/5/11/13.aowterrain"))));
        QNetworkReply *duplicate_elevation = duplicate_network.get(QNetworkRequest(QUrl(
            mixed_base + QStringLiteral("/terrain/v1/elevation?latitude=49&longitude=8"))));
        QNetworkReply *duplicate_grid = duplicate_network.get(QNetworkRequest(QUrl(
            mixed_base + QStringLiteral(
                "/terrain/v1/analysis/grid?west=8&south=49&east=9&north=50&columns=2&rows=2"))));

        timer.restart();
        bool mixed_queued = false;
        while (timer.elapsed() < 3000)
        {
            app.processEvents(QEventLoop::AllEvents, 20);
            mixed_queued = TerrainSingleFlightTestAccess::uniqueJobCount(mixed_server) == 1 &&
                TerrainSingleFlightTestAccess::elevationJobs(mixed_server) == 1 &&
                TerrainSingleFlightTestAccess::gridJobs(mixed_server) == 1 &&
                TerrainSingleFlightTestAccess::remoteAdmittedJobs(mixed_server) == 3 &&
                TerrainSingleFlightTestAccess::admittedJobs(mixed_server) == 3 &&
                !miss_reply->isFinished() && !elevation_reply->isFinished() &&
                !grid_reply->isFinished() && !duplicate_miss->isFinished() &&
                !duplicate_elevation->isFinished() && !duplicate_grid->isFinished();
            if (mixed_queued)
                break;
            QThread::msleep(1);
        }

        // A separate client manager prevents unrelated client-side connection
        // limits from masking server responsiveness under three pending requests.
        QNetworkAccessManager cached_network;
        QNetworkReply *cached_reply = cached_network.get(QNetworkRequest(QUrl(
            mixed_base + QStringLiteral("/terrain/v2/copernicus-glo30/5/11/12.aowterrain"))));
        timer.restart();
        while (!cached_reply->isFinished() && timer.elapsed() < 3000)
        {
            app.processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(1);
        }
        const bool cached_responsive = cached_reply->isFinished() &&
            cached_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200 &&
            cached_reply->readAll() == mixed_encoded &&
            !miss_reply->isFinished() && !elevation_reply->isFinished() &&
            !grid_reply->isFinished() && !duplicate_miss->isFinished() &&
            !duplicate_elevation->isFinished() && !duplicate_grid->isFinished();
        cached_reply->deleteLater();

        remote_release.release(2);
        timer.restart();
        while ((!miss_reply->isFinished() || !elevation_reply->isFinished() ||
                !grid_reply->isFinished() || !duplicate_miss->isFinished() ||
                !duplicate_elevation->isFinished() || !duplicate_grid->isFinished()) &&
               timer.elapsed() < 5000)
        {
            app.processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(1);
        }
        const bool drained = miss_reply->isFinished() && elevation_reply->isFinished() &&
            grid_reply->isFinished() && duplicate_miss->isFinished() &&
            duplicate_elevation->isFinished() && duplicate_grid->isFinished();
        const bool duplicate_results_match = drained &&
            miss_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute) ==
                duplicate_miss->attribute(QNetworkRequest::HttpStatusCodeAttribute) &&
            elevation_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute) ==
                duplicate_elevation->attribute(QNetworkRequest::HttpStatusCodeAttribute) &&
            grid_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute) ==
                duplicate_grid->attribute(QNetworkRequest::HttpStatusCodeAttribute) &&
            miss_reply->readAll() == duplicate_miss->readAll() &&
            elevation_reply->readAll() == duplicate_elevation->readAll() &&
            grid_reply->readAll() == duplicate_grid->readAll();
        miss_reply->deleteLater();
        elevation_reply->deleteLater();
        grid_reply->deleteLater();
        duplicate_miss->deleteLater();
        duplicate_elevation->deleteLater();
        duplicate_grid->deleteLater();
        app.processEvents(QEventLoop::AllEvents, 20);
        const bool budgets_cleared =
            TerrainSingleFlightTestAccess::uniqueJobCount(mixed_server) == 0 &&
            TerrainSingleFlightTestAccess::elevationJobs(mixed_server) == 0 &&
            TerrainSingleFlightTestAccess::gridJobs(mixed_server) == 0 &&
            TerrainSingleFlightTestAccess::remoteAdmittedJobs(mixed_server) == 0 &&
            TerrainSingleFlightTestAccess::admittedJobs(mixed_server) == 0;
        if (!mixed_queued || !cached_responsive || !drained ||
            !duplicate_results_match || !budgets_cleared)
        {
            std::cerr << "Mixed terrain workload isolation failed: queued=" << mixed_queued
                      << " cached=" << cached_responsive << " drained=" << drained
                      << " duplicates=" << duplicate_results_match
                      << " budgets=" << budgets_cleared << '\n';
            return 1;
        }
    }
    // A completed acquisition must release its remote slot before a blocked
    // CPU continuation runs, while retaining global admission until completion.
    // Disable providers to make acquisition deterministic and fully offline.
    {
        QTemporaryDir handoff_cache;
        if (!handoff_cache.isValid())
        {
            std::cerr << "Failed to create handoff test cache\n";
            return 1;
        }
        Server::Config handoff_config;
        handoff_config.port = 0;
        handoff_config.cache_directory = handoff_cache.path();
        handoff_config.terrain_cache_directory = handoff_cache.path() + "/terrain";
        handoff_config.map_remote_fetch_enabled = false;
        handoff_config.terrain_remote_fetch_enabled = true;
        handoff_config.copernicus_enabled = false;
        handoff_config.maximum_terrain_workers = 1;
        handoff_config.maximum_terrain_remote_workers = 1;
        handoff_config.maximum_terrain_jobs = 2;
        Server handoff_server(handoff_config);
        if (!handoff_server.start())
        {
            std::cerr << "Failed to start handoff test server\n";
            return 1;
        }
        QSemaphore cpu_entered;
        QSemaphore cpu_release;
        TerrainSingleFlightTestAccess::blockWorker(handoff_server, cpu_entered, cpu_release);
        if (!cpu_entered.tryAcquire(1, 3000))
        {
            cpu_release.release();
            std::cerr << "Failed to block CPU worker for handoff test\n";
            return 1;
        }
        QNetworkAccessManager handoff_network;
        const QUrl handoff_url(QStringLiteral(
            "http://127.0.0.1:%1/terrain/v2/copernicus-glo30/5/11/12.aowterrain")
            .arg(TerrainSingleFlightTestAccess::port(handoff_server)));
        QNetworkReply *handoff_reply = handoff_network.get(QNetworkRequest(handoff_url));
        timer.restart();
        bool acquired_and_queued = false;
        while (timer.elapsed() < 3000)
        {
            app.processEvents(QEventLoop::AllEvents, 20);
            acquired_and_queued = TerrainSingleFlightTestAccess::waiterCount(handoff_server) == 1 &&
                TerrainSingleFlightTestAccess::remoteAdmittedJobs(handoff_server) == 0 &&
                TerrainSingleFlightTestAccess::admittedJobs(handoff_server) == 1 &&
                !handoff_reply->isFinished();
            if (acquired_and_queued)
                break;
            QThread::msleep(1);
        }
        cpu_release.release();
        timer.restart();
        while (!handoff_reply->isFinished() && timer.elapsed() < 3000)
        {
            app.processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(1);
        }
        const bool finished = handoff_reply->isFinished();
        const int response_code = finished
            ? handoff_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() : 0;
        handoff_reply->deleteLater();
        app.processEvents(QEventLoop::AllEvents, 20);
        if (!acquired_and_queued || !finished || response_code == 200 ||
            TerrainSingleFlightTestAccess::admittedJobs(handoff_server) != 0 ||
            TerrainSingleFlightTestAccess::remoteAdmittedJobs(handoff_server) != 0)
        {
            std::cerr << "Terrain acquisition-to-CPU handoff did not release budgets correctly: "
                      << "queued=" << acquired_and_queued
                      << " finished=" << finished
                      << " status=" << response_code << '\n';
            return 1;
        }
    }
    // A grid acquisition must release remote admission before its CPU-only
    // sampling stage runs; the global job and byte reservations survive the
    // handoff. No providers are enabled, so this remains an offline test.
    {
        QTemporaryDir grid_handoff_cache;
        if (!grid_handoff_cache.isValid())
            return 1;
        Server::Config grid_handoff_config;
        grid_handoff_config.port = 0;
        grid_handoff_config.cache_directory = grid_handoff_cache.path();
        grid_handoff_config.terrain_cache_directory = grid_handoff_cache.path() + "/terrain";
        grid_handoff_config.map_remote_fetch_enabled = false;
        grid_handoff_config.terrain_remote_fetch_enabled = true;
        grid_handoff_config.copernicus_enabled = false;
        grid_handoff_config.maximum_terrain_workers = 1;
        grid_handoff_config.maximum_terrain_remote_workers = 1;
        grid_handoff_config.maximum_terrain_jobs = 2;
        Server grid_handoff_server(grid_handoff_config);
        if (!grid_handoff_server.start())
            return 1;
        QSemaphore grid_cpu_entered;
        QSemaphore grid_cpu_release;
        TerrainSingleFlightTestAccess::blockWorker(
            grid_handoff_server, grid_cpu_entered, grid_cpu_release);
        if (!grid_cpu_entered.tryAcquire(1, 3000))
        {
            grid_cpu_release.release();
            return 1;
        }
        QNetworkAccessManager grid_handoff_network;
        const QUrl grid_handoff_url(QStringLiteral(
            "http://127.0.0.1:%1/terrain/v1/analysis/grid?west=8&south=49&east=9&north=50&columns=2&rows=2")
            .arg(TerrainSingleFlightTestAccess::port(grid_handoff_server)));
        QNetworkReply *grid_handoff_reply = grid_handoff_network.get(
            QNetworkRequest(grid_handoff_url));
        timer.restart();
        bool grid_queued = false;
        while (timer.elapsed() < 3000)
        {
            app.processEvents(QEventLoop::AllEvents, 20);
            grid_queued = TerrainSingleFlightTestAccess::gridJobs(grid_handoff_server) == 1 &&
                TerrainSingleFlightTestAccess::remoteAdmittedJobs(grid_handoff_server) == 0 &&
                TerrainSingleFlightTestAccess::admittedJobs(grid_handoff_server) == 1 &&
                !grid_handoff_reply->isFinished();
            if (grid_queued)
                break;
            QThread::msleep(1);
        }
        grid_cpu_release.release();
        timer.restart();
        while (!grid_handoff_reply->isFinished() && timer.elapsed() < 3000)
        {
            app.processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(1);
        }
        const bool grid_finished = grid_handoff_reply->isFinished();
        const int grid_status = grid_finished
            ? grid_handoff_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt()
            : 0;
        grid_handoff_reply->deleteLater();
        app.processEvents(QEventLoop::AllEvents, 20);
        if (!grid_queued || !grid_finished || grid_status == 200 ||
            TerrainSingleFlightTestAccess::admittedJobs(grid_handoff_server) != 0 ||
            TerrainSingleFlightTestAccess::remoteAdmittedJobs(grid_handoff_server) != 0)
        {
            std::cerr << "Grid acquisition-to-CPU handoff regression failed: queued="
                      << grid_queued << " finished=" << grid_finished
                      << " status=" << grid_status << '\n';
            return 1;
        }
    }
    // Elevation acquisition releases remote admission before sampling starts.
    // With no providers enabled, both stages are deterministic and offline.
    {
        QTemporaryDir elevation_handoff_cache;
        if (!elevation_handoff_cache.isValid())
            return 1;
        Server::Config elevation_config;
        elevation_config.port = 0;
        elevation_config.cache_directory = elevation_handoff_cache.path();
        elevation_config.terrain_cache_directory = elevation_handoff_cache.path() + "/terrain";
        elevation_config.map_remote_fetch_enabled = false;
        elevation_config.terrain_remote_fetch_enabled = true;
        elevation_config.copernicus_enabled = false;
        elevation_config.maximum_terrain_workers = 1;
        elevation_config.maximum_terrain_remote_workers = 1;
        elevation_config.maximum_terrain_jobs = 2;
        Server elevation_server(elevation_config);
        if (!elevation_server.start())
            return 1;
        QSemaphore elevation_cpu_entered;
        QSemaphore elevation_cpu_release;
        TerrainSingleFlightTestAccess::blockWorker(
            elevation_server, elevation_cpu_entered, elevation_cpu_release);
        if (!elevation_cpu_entered.tryAcquire(1, 3000))
        {
            elevation_cpu_release.release();
            return 1;
        }
        QNetworkAccessManager elevation_network;
        const QUrl elevation_url(QStringLiteral(
            "http://127.0.0.1:%1/terrain/v1/elevation?dataset=copernicus-glo30&latitude=49&longitude=8")
            .arg(TerrainSingleFlightTestAccess::port(elevation_server)));
        QNetworkReply *elevation_reply = elevation_network.get(QNetworkRequest(elevation_url));
        timer.restart();
        bool elevation_queued = false;
        while (timer.elapsed() < 3000)
        {
            app.processEvents(QEventLoop::AllEvents, 20);
            elevation_queued = TerrainSingleFlightTestAccess::elevationJobs(elevation_server) == 1 &&
                TerrainSingleFlightTestAccess::remoteAdmittedJobs(elevation_server) == 0 &&
                TerrainSingleFlightTestAccess::admittedJobs(elevation_server) == 1 &&
                !elevation_reply->isFinished();
            if (elevation_queued)
                break;
            QThread::msleep(1);
        }
        elevation_cpu_release.release();
        timer.restart();
        while (!elevation_reply->isFinished() && timer.elapsed() < 3000)
        {
            app.processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(1);
        }
        const bool elevation_finished = elevation_reply->isFinished();
        const int elevation_status = elevation_finished
            ? elevation_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() : 0;
        elevation_reply->deleteLater();
        app.processEvents(QEventLoop::AllEvents, 20);
        if (!elevation_queued || !elevation_finished || elevation_status == 200 ||
            TerrainSingleFlightTestAccess::admittedJobs(elevation_server) != 0 ||
            TerrainSingleFlightTestAccess::remoteAdmittedJobs(elevation_server) != 0)
        {
            std::cerr << "Elevation acquisition-to-CPU handoff regression failed: queued="
                      << elevation_queued << " finished=" << elevation_finished
                      << " status=" << elevation_status << '\n';
            return 1;
        }
    }
    // Destroying the server while a post-acquisition CPU continuation is
    // queued must finish its future even when the queued completion callback
    // has not been dispatched by the event loop.
    {
        QTemporaryDir shutdown_cache;
        if (!shutdown_cache.isValid())
            return 1;
        Server::Config shutdown_config;
        shutdown_config.port = 0;
        shutdown_config.cache_directory = shutdown_cache.path();
        shutdown_config.terrain_cache_directory = shutdown_cache.path() + "/terrain";
        shutdown_config.map_remote_fetch_enabled = false;
        shutdown_config.terrain_remote_fetch_enabled = true;
        shutdown_config.copernicus_enabled = false;
        shutdown_config.maximum_terrain_workers = 1;
        shutdown_config.maximum_terrain_remote_workers = 1;
        shutdown_config.maximum_terrain_jobs = 2;
        Server *shutdown_server = new Server(shutdown_config);
        QSemaphore shutdown_cpu_entered;
        QSemaphore shutdown_cpu_release;
        TerrainSingleFlightTestAccess::blockWorker(
            *shutdown_server, shutdown_cpu_entered, shutdown_cpu_release);
        if (!shutdown_cpu_entered.tryAcquire(1, 3000))
        {
            shutdown_cpu_release.release();
            delete shutdown_server;
            std::cerr << "Failed to occupy CPU worker in shutdown regression\n";
            return 1;
        }
        QFuture<QHttpServerResponse> shutdown_future =
            TerrainSingleFlightTestAccess::submitTileDirect(
                *shutdown_server, QStringLiteral("copernicus-glo30"), 5, 11, 12);
        timer.restart();
        bool shutdown_queued = false;
        while (timer.elapsed() < 3000)
        {
            app.processEvents(QEventLoop::AllEvents, 20);
            shutdown_queued =
                TerrainSingleFlightTestAccess::remoteAdmittedJobs(*shutdown_server) == 0 &&
                TerrainSingleFlightTestAccess::admittedJobs(*shutdown_server) == 1 &&
                !shutdown_future.isFinished();
            if (shutdown_queued)
                break;
            QThread::msleep(1);
        }
        // No event-loop pumping after this release: the CPU task can finish,
        // but its queued callback must be drained safely by server destruction.
        shutdown_cpu_release.release();
        delete shutdown_server;
        if (!shutdown_queued || !shutdown_future.isFinished() ||
            shutdown_future.resultCount() != 1)
        {
            std::cerr << "Shutdown did not drain queued terrain handoff future: queued="
                      << shutdown_queued << " finished=" << shutdown_future.isFinished()
                      << " results=" << shutdown_future.resultCount() << '\n';
            return 1;
        }
    }
    // Elevation and grid continuations have the same shutdown contract as
    // tiles: remote acquisition may finish while CPU work is still queued.
    for (int kind = 0; kind < 2; ++kind)
    {
        QTemporaryDir cache;
        if (!cache.isValid())
            return 1;
        Server::Config config;
        config.port = 0;
        config.cache_directory = cache.path();
        config.terrain_cache_directory = cache.path() + "/terrain";
        config.map_remote_fetch_enabled = false;
        config.terrain_remote_fetch_enabled = true;
        config.copernicus_enabled = false;
        config.maximum_terrain_workers = 1;
        config.maximum_terrain_remote_workers = 1;
        config.maximum_terrain_jobs = 2;
        Server *server = new Server(config);
        QSemaphore entered;
        QSemaphore release;
        TerrainSingleFlightTestAccess::blockWorker(*server, entered, release);
        if (!entered.tryAcquire(1, 3000))
        {
            release.release();
            delete server;
            std::cerr << "Failed to occupy CPU worker for handoff shutdown test\n";
            return 1;
        }
        QFuture<QHttpServerResponse> future = kind == 0
            ? TerrainSingleFlightTestAccess::submitElevationDirect(*server)
            : TerrainSingleFlightTestAccess::submitGridDirect(*server);
        timer.restart();
        bool queued = false;
        while (timer.elapsed() < 3000)
        {
            app.processEvents(QEventLoop::AllEvents, 20);
            queued = TerrainSingleFlightTestAccess::remoteAdmittedJobs(*server) == 0 &&
                TerrainSingleFlightTestAccess::admittedJobs(*server) == 1 &&
                (kind == 0 ? TerrainSingleFlightTestAccess::elevationJobs(*server) == 1
                           : TerrainSingleFlightTestAccess::gridJobs(*server) == 1) &&
                !future.isFinished();
            if (queued)
                break;
            QThread::msleep(1);
        }
        release.release();
        delete server;
        if (!queued || !future.isFinished() || future.resultCount() != 1)
        {
            std::cerr << "Shutdown did not drain "
                      << (kind == 0 ? "elevation" : "grid")
                      << " handoff: queued=" << queued
                      << " finished=" << future.isFinished()
                      << " results=" << future.resultCount() << '\n';
            return 1;
        }
    }

    // Repeat live contention/shutdown to catch resource leakage over time.
    // Two real upstream transfers hold open while a cached tile is served.
    // Shutdown must cancel both replies and finish both terrain futures.
    for (int repetition = 0; repetition < lifecycle_repetitions; ++repetition)
    {
        std::promise<quint16> listen_promise;
        std::future<quint16> listen_future = listen_promise.get_future();
        std::atomic<int> upstream_connected{0};
        std::atomic<int> upstream_disconnected{0};
        std::thread upstream([&listen_promise, &upstream_connected,
                              &upstream_disconnected]()
        {
            QTcpServer upstream_server;
            if (!upstream_server.listen(QHostAddress::LocalHost, 0))
            {
                listen_promise.set_value(0);
                return;
            }
            listen_promise.set_value(upstream_server.serverPort());
            QList<QTcpSocket *> sockets;
            QHash<QTcpSocket *, QByteArray> requests;
            QSet<QTcpSocket *> responded;
            QElapsedTimer accept_deadline;
            accept_deadline.start();
            // Service all accepted connections together. The previous mock
            // waited for each request header before accepting another socket,
            // making the concurrency assertion sensitive to transport timing.
            while (responded.size() < 2 && accept_deadline.elapsed() < 5000)
            {
                if (upstream_server.waitForNewConnection(10))
                {
                    while (upstream_server.hasPendingConnections())
                    {
                        QTcpSocket *socket = upstream_server.nextPendingConnection();
                        sockets.append(socket);
                        requests.insert(socket, QByteArray());
                    }
                }
                for (QTcpSocket *socket : sockets)
                {
                    if (responded.contains(socket) ||
                        socket->state() == QAbstractSocket::UnconnectedState)
                        continue;
                    if (socket->bytesAvailable() == 0)
                        socket->waitForReadyRead(1);
                    requests[socket] += socket->readAll();
                    if (!requests[socket].contains("\r\n\r\n"))
                        continue;
                    if (!requests[socket].startsWith("GET "))
                        continue;
                    socket->write("HTTP/1.1 200 OK\r\nContent-Length: 1000\r\n"
                                  "ETag: \"stalled\"\r\nConnection: close\r\n\r\n"
                                  "partial-data");
                    socket->flush();
                    responded.insert(socket);
                    upstream_connected.fetch_add(1);
                }
            }
            // Both replies remain intentionally incomplete until shutdown.
            QElapsedTimer disconnect_deadline;
            disconnect_deadline.start();
            while (disconnect_deadline.elapsed() < 6000)
            {
                int disconnected = 0;
                for (QTcpSocket *socket : sockets)
                {
                    if (socket->state() != QAbstractSocket::UnconnectedState)
                        socket->waitForDisconnected(50);
                    if (socket->state() == QAbstractSocket::UnconnectedState)
                        ++disconnected;
                }
                if (disconnected == sockets.size())
                    break;
            }
            for (QTcpSocket *socket : sockets)
            {
                if (socket->state() == QAbstractSocket::UnconnectedState)
                    upstream_disconnected.fetch_add(1);
                delete socket;
            }
        });
        const quint16 upstream_port = listen_future.get();
        if (upstream_port == 0)
        {
            upstream.join();
            std::cerr << "Failed to bind loopback terrain upstream\n";
            return 1;
        }
        QTemporaryDir live_cache;
        if (!live_cache.isValid())
        {
            upstream.join();
            return 1;
        }
        Server::Config live_config;
        live_config.port = 0;
        live_config.cache_directory = live_cache.path();
        live_config.terrain_cache_directory = live_cache.path() + "/terrain";
        live_config.map_remote_fetch_enabled = false;
        live_config.terrain_remote_fetch_enabled = true;
        live_config.maximum_terrain_workers = 1;
        live_config.maximum_terrain_remote_workers = 2;
        live_config.maximum_terrain_jobs = 4;
        live_config.terrain_integration_source_url = QUrl(
            QStringLiteral("http://127.0.0.1:%1/source.tif").arg(upstream_port));
        Server *live_server = new Server(live_config);
        if (!live_server->start())
        {
            delete live_server;
            upstream.join();
            std::cerr << "Failed to start live acquisition test server\n";
            return 1;
        }
        Aowis::Map::TerrainTile tile;
        tile.dataset = QStringLiteral("copernicus-glo30");
        tile.address = {8, 100, 100};
        tile.nominal_resolution_m = 30.0;
        tile.vertical_datum = Aowis::Map::TerrainVerticalDatum::Egm96;
        tile.elevations_m.fill(31.0f, Aowis::Map::TerrainTileSampleCount);
        QString tile_error;
        const QByteArray cached_bytes = Aowis::Map::encodeTerrainTile(tile, &tile_error);
        const QString cached_path = TerrainSingleFlightTestAccess::normalizedTilePath(
            *live_server, tile.dataset, tile.address);
        QDir().mkpath(QFileInfo(cached_path).absolutePath());
        QSaveFile cached_output(cached_path);
        const bool saved_cache = !cached_bytes.isEmpty() &&
            cached_output.open(QIODevice::WriteOnly) &&
            cached_output.write(cached_bytes) == cached_bytes.size() &&
            cached_output.commit();
        if (!saved_cache)
        {
            delete live_server;
            upstream.join();
            std::cerr << "Failed to seed cached live-test tile\n";
            return 1;
        }
        QFuture<QHttpServerResponse> stalled_future =
            TerrainSingleFlightTestAccess::submitTileDirect(
                *live_server, QStringLiteral("copernicus-glo30"), 8, 101, 100);
        QFuture<QHttpServerResponse> second_stalled_future =
            TerrainSingleFlightTestAccess::submitTileDirect(
                *live_server, QStringLiteral("copernicus-glo30"), 8, 160, 100);
        QElapsedTimer waiting;
        waiting.start();
        while (upstream_connected.load() < 2 && waiting.elapsed() < 4000)
        {
            app.processEvents(QEventLoop::AllEvents, 10);
            QThread::msleep(1);
        }
        QNetworkAccessManager cached_network;
        QNetworkReply *cached_reply = cached_network.get(QNetworkRequest(QUrl(
            QStringLiteral("http://127.0.0.1:%1/terrain/v2/copernicus-glo30/8/100/100.aowterrain")
                .arg(TerrainSingleFlightTestAccess::port(*live_server)))));
        waiting.restart();
        while (!cached_reply->isFinished() && waiting.elapsed() < 3000)
        {
            app.processEvents(QEventLoop::AllEvents, 10);
            QThread::msleep(1);
        }
        const bool cached_ok = cached_reply->isFinished() &&
            cached_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200 &&
            cached_reply->readAll() == cached_bytes;
        cached_reply->deleteLater();
        const int remote_jobs_before_shutdown =
            TerrainSingleFlightTestAccess::remoteAdmittedJobs(*live_server);
        const int global_jobs_before_shutdown =
            TerrainSingleFlightTestAccess::admittedJobs(*live_server);
        const int tile_jobs_before_shutdown =
            TerrainSingleFlightTestAccess::uniqueJobCount(*live_server);
        const bool first_finished_before_shutdown = stalled_future.isFinished();
        const bool second_finished_before_shutdown = second_stalled_future.isFinished();
        const bool active_before_shutdown = upstream_connected.load() == 2 &&
            remote_jobs_before_shutdown == 2 && global_jobs_before_shutdown == 2 &&
            tile_jobs_before_shutdown == 2 &&
            !first_finished_before_shutdown && !second_finished_before_shutdown;
        delete live_server;
        upstream.join();
        if (!active_before_shutdown || !cached_ok ||
            !stalled_future.isFinished() || stalled_future.resultCount() != 1 ||
            !second_stalled_future.isFinished() || second_stalled_future.resultCount() != 1 ||
            upstream_disconnected.load() != 2)
        {
            std::cerr << "Live upstream contention/shutdown failed: active="
                      << active_before_shutdown << " cached=" << cached_ok
                      << " future=" << stalled_future.isFinished()
                      << " second=" << second_stalled_future.isFinished()
                      << " connections=" << upstream_connected.load()
                      << " disconnected=" << upstream_disconnected.load()
                      << " remote_jobs=" << remote_jobs_before_shutdown
                      << " global_jobs=" << global_jobs_before_shutdown
                      << " tile_jobs=" << tile_jobs_before_shutdown
                      << " first_finished_before_shutdown=" << first_finished_before_shutdown
                      << " second_finished_before_shutdown=" << second_finished_before_shutdown
                      << " repetition=" << repetition << '\n';
            return 1;
        }
    }
    return 0;
}
