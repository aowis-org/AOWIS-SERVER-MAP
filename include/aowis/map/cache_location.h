#ifndef AOWIS_MAP_CACHE_LOCATION_H
#define AOWIS_MAP_CACHE_LOCATION_H

#include <aowis/map/cache_storage.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace Aowis::Map
{

enum class CacheLocationKind { Raster, Terrain };

// An opened folder with cached files. Its files stay where they are for as long
// as somebody holds it.
struct CacheFolder
{
    CacheFolder(CacheLocationKind kind, const std::filesystem::path &root, bool must_exist, std::uint64_t id);
    CacheFolder(const CacheFolder &) = delete;
    CacheFolder &operator=(const CacheFolder &) = delete;

    // False when a folder that must exist is gone. Nothing may be created then.
    bool present() const;

    // Raster: the folder with the providers. Terrain: the one that has
    // "normalized", "providers" and "offline-packages".
    const std::filesystem::path root;
    // The tiles that the access index knows: root, or root/normalized.
    const std::filesystem::path tiles;
    const bool must_exist;
    // Different each time a folder is opened, also when it is the same again.
    const std::uint64_t id;
    mutable CacheAccessIndex index;
};

using CacheFolderUse = std::shared_ptr<const CacheFolder>;

// Which folder is used at the moment. All MapTiles or TerrainData instances of
// an application share one location, so its folder changes for all of them at
// once, without a restart, and they share the access index, too: only then can
// the storage limit delete files. Thread-safe.
class CacheLocation final
{
public:
    explicit CacheLocation(CacheLocationKind kind);
    ~CacheLocation();
    CacheLocation(const CacheLocation &) = delete;
    CacheLocation &operator=(const CacheLocation &) = delete;

    CacheLocationKind kind() const;

    // Null while there is no folder. Hold it only during one access.
    CacheFolderUse read() const;
    // For adding, changing or deleting files. Waits while writing is paused, so
    // a thread must not hold one when it asks for another.
    CacheFolderUse write() const;
    // Does not wait: null while writing is paused.
    CacheFolderUse tryWrite() const;

    // With must_exist the folder is on a drive that can be away: it is never
    // created, and nothing is written once it has disappeared.
    void open(const std::filesystem::path &root, bool must_exist = false);
    // No folder from now on. The reason is what requests for terrain answer.
    void close(const std::string &reason);
    std::string closedReason() const;

    // The storage limit, also for folders that are opened later.
    bool setStoragePolicy(const CacheStoragePolicy &policy);

    // Lets no new writer in and waits until the present ones are done. False,
    // and nothing is paused, when give_up returned true before that.
    bool pauseWriting(const std::function<bool()> &give_up);
    void resumeWriting();

private:
    struct State;
    std::shared_ptr<State> state;
};

} // namespace Aowis::Map

#endif
