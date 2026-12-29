#ifndef AOWIS_MAP_CACHE_MOVE_H
#define AOWIS_MAP_CACHE_MOVE_H

#include <aowis/map/cache_location.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace Aowis::Map
{

struct CacheFolderSize
{
    std::uint64_t files = 0;
    std::uint64_t bytes = 0;
    bool complete = true; // false after an error or when canceled
};

// Tiles, terrain and what belongs to them; no databases, locks or unfinished
// downloads. Reads the whole folder: call it on a worker.
CacheFolderSize cacheFolderSize(CacheLocationKind kind, const std::filesystem::path &root,
                                const std::function<bool()> &canceled = {});
bool cacheFolderHasFiles(CacheLocationKind kind, const std::filesystem::path &root);

// Moves the files of a location to another folder while they are used, or
// deletes them. An object does one thing once, on a worker thread; cancel(),
// stop() and progress() may be called from any thread. See docs/cache-storage.md.
class CacheMove final
{
public:
    enum class Stage { Counting, Copying, Waiting, Deleting };
    enum class Outcome { Done, Canceled, Failed };
    enum class Problem
    {
        None,
        UsedElsewhere, // by another application
        Overlap, // one folder is inside the other
        NoSpace, // detail: the bytes that are missing
        CannotRead, // detail: the file
        CannotWrite, // detail: the file or folder
        Damaged, // the copy differs; detail: the file
        NotSaved // the application could not remember the new folder
    };
    struct Progress
    {
        Stage stage = Stage::Counting;
        std::uint64_t files_done = 0;
        std::uint64_t files_total = 0;
        std::uint64_t bytes_done = 0;
        std::uint64_t bytes_total = 0;
    };

    CacheMove();
    ~CacheMove();

    // Copies, compares, changes the location and deletes the originals. Both
    // folders exist. remember is called at the moment from which the new folder
    // counts, before anybody uses it; false keeps the old one.
    Outcome move(CacheLocation &location, const std::filesystem::path &to, bool to_must_exist,
                 const std::function<bool()> &remember);
    // The end of a move whose application stopped after remember. Files that the
    // new folder does not have are copied before they are deleted.
    Outcome finish(CacheLocationKind kind, const std::filesystem::path &from, const std::filesystem::path &to);
    // For a move whose application stopped before remember: deletes the copies.
    Outcome discard(CacheLocationKind kind, const std::filesystem::path &copy);
    // Deletes all files of the location, which stays usable meanwhile.
    Outcome clear(CacheLocation &location);
    // For a clear() whose application stopped: deletes what was already put aside.
    Outcome sweep(CacheLocationKind kind, const std::filesystem::path &root);

    // A move that is canceled before remember deletes its copies. Afterwards
    // there is nothing to cancel.
    void cancel();
    // The application ends: as soon as possible, and without tidying up.
    void stop();

    Progress progress() const;
    Problem problem() const;
    std::string detail() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace Aowis::Map

#endif
