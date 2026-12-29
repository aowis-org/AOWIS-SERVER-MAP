#include <aowis/map/cache_location.h>
#include <aowis/map/cache_move.h>
#include <aowis/map/maptiles.h>
#include <aowis/map/terrain_data.h>

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <thread>

using namespace Aowis::Map;

namespace
{
const QString Provider = QStringLiteral("test-provider");
const QString Dataset = QStringLiteral("copernicus-glo30");
constexpr std::chrono::seconds Patience(20);

void require(bool condition, const char *description)
{
    if (condition) return;
    std::cerr << description << '\n';
    std::exit(EXIT_FAILURE);
}

std::filesystem::path native(const QString &path)
{
    return std::filesystem::path(path.toStdU16String());
}

void write(const QString &path, const QByteArray &data)
{
    require(QDir().mkpath(QFileInfo(path).absolutePath()), "Cannot create a folder");
    QFile file(path);
    require(file.open(QIODevice::WriteOnly) && file.write(data) == data.size(), "Cannot write a file");
}

QByteArray read(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

QByteArray fingerprint(const QString &url)
{
    return QCryptographicHash::hash(url.toUtf8(), QCryptographicHash::Sha256).toHex();
}

bool eventually(const std::function<bool()> &condition)
{
    const std::chrono::steady_clock::time_point until = std::chrono::steady_clock::now() + Patience;
    while (!condition())
    {
        if (std::chrono::steady_clock::now() > until) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

// Nothing is ever fetched: the address does not answer.
MapProvider provider(const QString &url)
{
    MapProvider result = defaultMapProviders().first();
    result.id = Provider;
    result.url_template = url;
    result.enabled = true;
    return result;
}

const QString Url = QStringLiteral("http://127.0.0.1:1/{z}/{x}/{y}.png");

bool delivers(MapTiles &tiles, int x, const QByteArray &data)
{
    const MapTiles::TileRequestResult result = tiles.getTile(Provider, 6, x, 20, QStringLiteral("key"));
    return result.status == MapTiles::TileRequestStatus::Ready && result.data == data;
}

QString tilePath(const QString &root, int x)
{
    return QStringLiteral("%1/%2/6/%3/20.png").arg(root, Provider).arg(x);
}

void writeTiles(const QString &root, int count)
{
    write(root + QLatin1Char('/') + Provider + QStringLiteral("/.upstream-url.sha256"), fingerprint(Url));
    for (int x = 0; x < count; ++x) write(tilePath(root, x), QByteArray("tile ") + QByteArray::number(x));
}

TerrainTile terrainTile(quint32 x)
{
    TerrainTile tile;
    tile.dataset = Dataset;
    tile.address = {14, x, 7643};
    tile.nominal_resolution_m = 30.0;
    tile.vertical_datum = TerrainVerticalDatum::Egm2008;
    tile.elevations_m.fill(float(x), TerrainTileSampleCount);
    return tile;
}

void writeTerrain(const QString &root, quint32 x)
{
    write(root + QStringLiteral("/normalized/") + normalizedTerrainTileRelativePath(Dataset, {14, x, 7643}),
          encodeTerrainTile(terrainTile(x)));
}

const std::function<bool()> Agree = [] { return true; };

// base: where the files are now. elsewhere: possibly on another file system.
void movesTilesInUse(const QString &base, const QString &elsewhere)
{
    const QString from = base + QStringLiteral("/tiles");
    const QString to = elsewhere + QStringLiteral("/tiles");
    writeTiles(from, 40);
    write(from + QStringLiteral("/provider-catalogs/a.json"), "catalog");
    write(from + QStringLiteral("/notes.txt"), "mine");
    write(tilePath(from, 1) + QStringLiteral(".aB3xYz"), "interrupted");
    // The new folder was used before, with another address of this provider.
    write(to + QLatin1Char('/') + Provider + QStringLiteral("/.upstream-url.sha256"), fingerprint(QStringLiteral("other")));
    write(tilePath(to, 3), "tile of the other address");
    require(QDir().mkpath(to), "Cannot create the new folder");

    const std::shared_ptr<CacheLocation> location = std::make_shared<CacheLocation>(CacheLocationKind::Raster);
    location->open(native(from));
    MapTiles first(location), second(location);
    first.configureProviders({provider(Url)}, {}, {});
    second.configureProviders({provider(Url)}, {}, {});
    require(delivers(first, 3, "tile 3"), "A tile is not read from the first folder");
    require(cacheFolderSize(CacheLocationKind::Raster, native(from)).files == 41, "Wrong number of files");

    CacheMove move;
    int asked = 0;
    const CacheMove::Outcome outcome = move.move(*location, native(to), true, [&]
    {
        ++asked;
        // Nobody writes now, and what there is can still be read.
        return !location->tryWrite() && delivers(second, 5, "tile 5");
    });
    require(outcome == CacheMove::Outcome::Done && asked == 1, "Tiles were not moved");
    require(move.progress().files_done == move.progress().files_total && move.progress().files_total == 41,
            "Wrong progress");
    require(bool(location->tryWrite()), "Writing goes on after a move");
    require(delivers(first, 3, "tile 3") && delivers(second, 39, "tile 39"), "Moved tiles are not found");
    require(read(tilePath(to, 3)) == "tile of the other address", "Tiles of two addresses were mixed");
    require(!QFileInfo::exists(from + QLatin1Char('/') + Provider), "Tiles were left behind");
    require(read(from + QStringLiteral("/notes.txt")) == "mine" &&
            read(from + QStringLiteral("/provider-catalogs/a.json")) == "catalog", "Files of others were touched");
    const CacheFolderUse folder = location->read();
    require(folder->index.lastAccess(first.cacheProtectionNamespace(Provider) + "/6/3/20").has_value() ||
            folder->index.lastAccess(Provider.toStdString() + "/6/3/20").has_value(),
            "The last use of a tile was forgotten");
}

void limitWorksForAllUsers(const QString &base)
{
    const QString root = base + QStringLiteral("/limited");
    writeTiles(root, 20);
    const std::shared_ptr<CacheLocation> location = std::make_shared<CacheLocation>(CacheLocationKind::Raster);
    require(location->setStoragePolicy({60, 85, false}), "No limit without a folder");
    location->open(native(root));
    MapTiles first(location), second(location);
    // Two users of the folder in one application must not block the limit.
    const CacheCleanupResult result = const_cast<CacheAccessIndex &>(location->read()->index).cleanupNow();
    require(!result.shared_root && result.target_reached && result.deleted_files > 0 &&
            result.remaining_bytes <= 60, "The limit did not delete anything");

    CacheAccessIndex other_application(native(root));
    CacheMove move;
    require(move.clear(*location) == CacheMove::Outcome::Failed &&
            move.problem() == CacheMove::Problem::UsedElsewhere, "Files of another application were deleted");
}

void movesTerrainInUse(const QString &base, const QString &elsewhere)
{
    const QString from = base + QStringLiteral("/terrain");
    const QString to = elsewhere + QStringLiteral("/terrain");
    writeTerrain(from, 9020);
    const QByteArray source(3 * 1024 * 1024 + 17, 's');
    write(from + QStringLiteral("/providers/copernicus/a.tif"), source);
    write(from + QStringLiteral("/providers/copernicus/b.tif.partial"), "half");
    write(from + QStringLiteral("/offline-packages/p.aowpack"), "pack");
    require(QDir().mkpath(to), "Cannot create the new folder");

    TerrainData::Config config;
    config.remote_fetch_enabled = false;
    config.cache_location = std::make_shared<CacheLocation>(CacheLocationKind::Terrain);
    config.cache_location->close("Connect the drive");
    TerrainData terrain(config);
    QString error;
    require(terrain.initialize(&error), "Terrain without a folder cannot be used later");
    require(terrain.terrainTile(Dataset, {14, 9020, 7643}).error_message == QStringLiteral("Connect the drive"),
            "The reason is not told");
    require(terrain.acquireGridSources({Dataset, {13.0, 52.0, 13.1, 52.1}, 8, 8, false}).status ==
            TerrainProviderFetchStatus::Ready, "Nothing to acquire without downloads");
    const TerrainAnalysisGridResult grid = terrain.analysisGrid({Dataset, {13.0, 52.0, 13.1, 52.1}, 8, 8, false});
    require(grid.status == TerrainProviderFetchStatus::SourceReadError &&
            grid.error_message == QStringLiteral("Connect the drive"), "A calculation is not told the reason");
    config.cache_location->open(native(from));
    require(terrain.terrainTile(Dataset, {14, 9020, 7643}).status == TerrainTileLookupStatus::Ready,
            "Terrain is not read after its folder was opened");

    // A download that began before the move ends in the old folder, and its
    // file is moved, too.
    CacheFolderUse download = config.cache_location->write();
    CacheMove move;
    std::atomic<bool> done{false};
    CacheMove::Outcome outcome = CacheMove::Outcome::Failed;
    std::thread worker([&]
    {
        outcome = move.move(*config.cache_location, native(to), true, Agree);
        done.store(true);
    });
    require(eventually([&move] { return move.progress().stage == CacheMove::Stage::Waiting; }), "The move does not wait");
    writeTerrain(from, 9021);
    require(!done.load(), "The move did not wait for a download");
    download.reset();
    worker.join();
    require(outcome == CacheMove::Outcome::Done, "Terrain was not moved");
    require(terrain.storagePaths().root == QDir(to).absolutePath(), "Terrain still uses the old folder");
    require(terrain.terrainTile(Dataset, {14, 9020, 7643}).status == TerrainTileLookupStatus::Ready &&
            terrain.terrainTile(Dataset, {14, 9021, 7643}).status == TerrainTileLookupStatus::Ready,
            "Moved terrain is not found");
    require(read(to + QStringLiteral("/providers/copernicus/a.tif")) == source &&
            read(to + QStringLiteral("/offline-packages/p.aowpack")) == "pack", "Terrain files are missing");
    require(!QFileInfo::exists(to + QStringLiteral("/providers/copernicus/b.tif.partial")),
            "An unfinished download was moved");
    require(QDir(from).isEmpty(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot), "Terrain was left behind");
    require(config.cache_location->read()->must_exist, "The new folder may be away");
}

void abortLeavesEverything(const QString &base, const QString &elsewhere)
{
    const QString from = base + QStringLiteral("/kept");
    const QString to = elsewhere + QStringLiteral("/aborted");
    writeTiles(from, 30);
    require(QDir().mkpath(to), "Cannot create the new folder");
    CacheLocation location(CacheLocationKind::Raster);
    location.open(native(from));
    const auto untouched = [&]
    {
        return cacheFolderSize(CacheLocationKind::Raster, native(from)).files == 31 &&
            location.read()->root == native(from) && bool(location.tryWrite()) &&
            QDir(to).isEmpty(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot);
    };
    {
        CacheMove move;
        require(move.move(location, native(to), true, [] { return false; }) == CacheMove::Outcome::Failed &&
                move.problem() == CacheMove::Problem::NotSaved && untouched(), "A move that was not saved had effects");
    }
    {
        CacheMove move;
        const CacheFolderUse writer = location.write();
        std::thread canceler([&move]
        {
            (void)eventually([&move] { return move.progress().stage == CacheMove::Stage::Waiting; });
            move.cancel();
        });
        const CacheMove::Outcome outcome = move.move(location, native(to), true, Agree);
        canceler.join();
        require(outcome == CacheMove::Outcome::Canceled && untouched(), "An aborted move had effects");
    }
    {
        CacheMove move;
        require(move.move(location, native(from + QStringLiteral("/inside")), true, Agree) == CacheMove::Outcome::Failed &&
                move.problem() == CacheMove::Problem::Overlap, "A folder was moved into itself");
    }
    // What was there before an aborted move stays.
    writeTiles(to, 2);
    {
        CacheMove move;
        require(move.move(location, native(to), true, [] { return false; }) == CacheMove::Outcome::Failed &&
                cacheFolderSize(CacheLocationKind::Raster, native(to)).files == 3, "Former tiles were deleted");
    }
}

void goesOnAfterTheApplicationStopped(const QString &base, const QString &elsewhere)
{
    const QString from = base + QStringLiteral("/before");
    const QString to = elsewhere + QStringLiteral("/after");
    writeTiles(from, 10);
    writeTiles(to, 9);
    write(tilePath(to, 4), "newer");
    {
        CacheMove move;
        require(move.finish(CacheLocationKind::Raster, native(from), native(to)) == CacheMove::Outcome::Done,
                "A move was not finished");
    }
    require(read(tilePath(to, 9)) == "tile 9" && read(tilePath(to, 4)) == "newer", "Finishing lost a tile");
    require(!cacheFolderHasFiles(CacheLocationKind::Raster, native(from)), "Finishing left files behind");
    write(to + QStringLiteral("/marker.json"), "not a tile");
    CacheMove move;
    require(move.discard(CacheLocationKind::Raster, native(to)) == CacheMove::Outcome::Done &&
            !QFileInfo::exists(to + QLatin1Char('/') + Provider) &&
            QFileInfo::exists(to + QStringLiteral("/marker.json")), "The copies were not deleted");
}

void clearsWhileInUse(const QString &base)
{
    const QString root = base + QStringLiteral("/cleared");
    writeTiles(root, 10);
    write(root + QStringLiteral("/provider-catalogs/a.json"), "catalog");
    const std::shared_ptr<CacheLocation> location = std::make_shared<CacheLocation>(CacheLocationKind::Raster);
    location->open(native(root));
    MapTiles tiles(location);
    tiles.configureProviders({provider(Url)}, {}, {});
    require(delivers(tiles, 2, "tile 2"), "A tile is not read before clearing");
    CacheMove move;
    require(move.clear(*location) == CacheMove::Outcome::Done, "Clearing failed");
    require(cacheFolderSize(CacheLocationKind::Raster, native(root)).files == 0, "Clearing left tiles");
    require(!delivers(tiles, 2, "tile 2"), "A deleted tile is still in memory");
    require(QFileInfo::exists(root + QStringLiteral("/provider-catalogs/a.json")), "Clearing deleted a catalog");

    write(root + QStringLiteral("/.aowis-deleted-1/6/1/1.png"), "rest");
    CacheMove rest;
    require(rest.sweep(CacheLocationKind::Raster, native(root)) == CacheMove::Outcome::Done &&
            !QFileInfo::exists(root + QStringLiteral("/.aowis-deleted-1")), "The rest was not deleted");
}

void writesNothingToAMissingDrive(const QString &base)
{
    const QString drive = base + QStringLiteral("/drive");
    const QString root = drive + QStringLiteral("/maptiles");
    writeTiles(root, 3);
    const std::shared_ptr<CacheLocation> location = std::make_shared<CacheLocation>(CacheLocationKind::Raster);
    location->open(native(root), true);
    MapTiles tiles(location);
    tiles.configureProviders({provider(Url)}, {}, {});
    require(delivers(tiles, 1, "tile 1"), "A tile is not read from the drive");
    // Pulled out: the empty mount point stays.
    require(QDir().rename(root, base + QStringLiteral("/pulled-out")), "Cannot take the drive away");
    require(!location->read()->present(), "The missing drive is not noticed");
    require(delivers(tiles, 1, "tile 1"), "Tiles in memory are still shown");
    (void)tiles.getTile(Provider, 6, 2, 20, QStringLiteral("key"));
    location->close("away");
    require(!location->read() && delivers(tiles, 1, "tile 1"), "Tiles in memory are lost without the drive");
    require(QDir(drive).isEmpty(), "Files were written below the mount point");
    require(tiles.deleteTiles(Provider, 6, 0, 1, 20, 20) == -2, "Deleting without a folder has to fail");
    require(QDir().rename(base + QStringLiteral("/pulled-out"), root), "Cannot bring the drive back");
    location->open(native(root), true);
    require(delivers(tiles, 2, "tile 2"), "A tile is not read once the drive is back");
}
}

int main(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    setCacheMinimumFreeBytes(0);
    // Two file systems, where there are: files are copied then. Within one of
    // them they only get another name.
    const QString memory = QStringLiteral("/dev/shm");
    for (const bool other_drive : {false, true})
    {
        if (other_drive && !QFileInfo(memory).isWritable()) continue;
        QTemporaryDir base;
        QTemporaryDir elsewhere(other_drive ? memory + QStringLiteral("/aowis-map-XXXXXX")
                                            : QDir::tempPath() + QStringLiteral("/aowis-map-XXXXXX"));
        require(base.isValid() && elsewhere.isValid(), "Cannot create test folders");
        movesTilesInUse(base.path(), elsewhere.path());
        movesTerrainInUse(base.path(), elsewhere.path());
        abortLeavesEverything(base.path(), elsewhere.path());
        goesOnAfterTheApplicationStopped(base.path(), elsewhere.path());
        limitWorksForAllUsers(base.path());
        clearsWhileInUse(base.path());
        writesNothingToAMissingDrive(base.path());
    }
    std::cout << "Cache location tests passed\n";
    return 0;
}
