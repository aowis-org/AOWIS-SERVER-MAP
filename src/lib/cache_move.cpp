#include <aowis/map/cache_move.h>

#include <QCryptographicHash>
#include <QFile>
#include <QString>

#include <algorithm>
#include <array>
#include <chrono>
#include <map>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/statvfs.h>
#include <unistd.h>
#endif

namespace Aowis::Map
{
namespace
{
namespace fs = std::filesystem;

constexpr const char *SourceMarker = ".upstream-url.sha256";
constexpr const char *ProviderCatalogs = "provider-catalogs"; // stays with the settings of the application
constexpr const char *CopySuffix = ".aowis-copy";
constexpr const char *DeletedPrefix = ".aowis-deleted-";
constexpr std::size_t VariantNameLength = 16;
constexpr qint64 CopyBlockBytes = 1024 * 1024;
// Copies are written through to the drive and compared in batches: doing that
// for each of a million small files would take days.
constexpr std::size_t BatchFiles = 512;
constexpr std::uint64_t BatchBytes = 128ULL * 1024 * 1024;
#ifndef __linux__
// Elsewhere files are written through one by one, so only those that are worth it.
constexpr std::uint64_t WriteThroughBytes = 1024 * 1024;
#endif
// FAT remembers times in steps of two seconds.
constexpr std::chrono::seconds TimeTolerance(2);

enum class Role
{
    None, // not ours, or it belongs to one folder only
    Keep, // moved with the folder
    Rubbish // unfinished downloads, locks, temporary files
};

struct Entry
{
    fs::path path;
    fs::path relative;
    std::uint64_t size = 0;
};

QString text(const fs::path &path)
{
    return QString::fromStdU16String(path.u16string());
}

std::string message(const fs::path &path) // UTF-8 on every system
{
    const std::u8string name = path.u8string();
    return std::string(name.begin(), name.end());
}

bool endsWith(const std::string &name, const char *suffix)
{
    return name.ends_with(suffix);
}

// "5.png.Xa3bQz": what a download that was interrupted leaves behind.
bool temporaryOf(const fs::path &file, std::initializer_list<const char *> extensions)
{
    const std::string inner = file.stem().extension().string();
    return !inner.empty() && std::any_of(extensions.begin(), extensions.end(),
        [&inner](const char *extension) { return inner == extension; });
}

Role role(CacheLocationKind kind, const fs::path &relative)
{
    const std::string top = message(*relative.begin());
    const std::string name = message(relative.filename());
    const std::string extension = relative.extension().string();
    // clear() was interrupted.
    if (top.starts_with(DeletedPrefix) || (relative.has_parent_path() &&
        message(*std::next(relative.begin())).starts_with(DeletedPrefix))) return Role::Rubbish;
    if (endsWith(name, CopySuffix)) return Role::Rubbish;
    if (kind == CacheLocationKind::Raster)
    {
        if (!relative.has_parent_path() || top.starts_with('.') || top == ProviderCatalogs) return Role::None;
        if (extension == ".png" || extension == ".jpg" || extension == ".webp" || name == SourceMarker ||
            endsWith(name, ".http.json")) return Role::Keep;
        return temporaryOf(relative, {".png", ".jpg", ".webp", ".sha256"}) ? Role::Rubbish : Role::None;
    }
    if (top == "offline-packages") return Role::Keep;
    if (top == "normalized")
        return extension == ".aowterrain" ? Role::Keep
            : endsWith(name, ".aowterrain.lock") || temporaryOf(relative, {".aowterrain"}) ? Role::Rubbish : Role::None;
    if (top == "providers")
        return extension == ".tif" || extension == ".tiff" ? Role::Keep
            : name.find(".tif") != std::string::npos ? Role::Rubbish : Role::None;
    return Role::None;
}

// Calls use for each file until it returns false. False after an error; files
// and folders that disappear meanwhile are none.
bool eachFile(CacheLocationKind kind, const fs::path &root,
              const std::function<bool(const Entry &, Role)> &use, fs::path *unreadable = nullptr)
{
    std::error_code error;
    if (!fs::is_directory(root, error)) return !error || error == std::errc::no_such_file_or_directory;
    std::vector<fs::path> folders{root};
    bool complete = true;
    while (!folders.empty())
    {
        const fs::path folder = std::move(folders.back());
        folders.pop_back();
        fs::directory_iterator entry(folder, error);
        const fs::directory_iterator end;
        for (; !error && entry != end; entry.increment(error))
        {
            std::error_code gone;
            const fs::file_status status = entry->symlink_status(gone);
            if (gone) continue;
            if (fs::is_directory(status))
            {
                folders.push_back(entry->path());
                continue;
            }
            if (!fs::is_regular_file(status)) continue;
            Entry file{entry->path(), entry->path().lexically_relative(root), 0};
            const Role file_role = role(kind, file.relative);
            if (file_role == Role::None) continue;
            file.size = entry->file_size(gone);
            if (!gone && !use(file, file_role)) return complete;
        }
        if (error && error != std::errc::no_such_file_or_directory)
        {
            if (unreadable != nullptr) *unreadable = folder;
            complete = false;
        }
        error.clear();
    }
    return complete;
}

// Empty folders below root, not root itself.
void removeEmptyFolders(const fs::path &folder, bool itself)
{
    std::error_code error;
    std::vector<fs::path> children;
    for (fs::directory_iterator entry(folder, error), end; !error && entry != end; entry.increment(error))
    {
        std::error_code gone;
        if (fs::is_directory(entry->symlink_status(gone)) && !gone) children.push_back(entry->path());
    }
    for (const fs::path &child : children) removeEmptyFolders(child, true);
    // Only succeeds when it is empty.
    if (itself) fs::remove(folder, error);
}

std::string readMarker(const fs::path &folder)
{
    QFile file(text(folder / SourceMarker));
    return file.open(QIODevice::ReadOnly) ? file.read(256).trimmed().toStdString() : std::string();
}

std::optional<QByteArray> digest(QFile &file)
{
    QCryptographicHash hash(QCryptographicHash::Sha256);
    QByteArray block(CopyBlockBytes, Qt::Uninitialized);
    for (;;)
    {
        const qint64 count = file.read(block.data(), block.size());
        if (count < 0) return std::nullopt;
        if (count == 0) return hash.result();
        hash.addData(QByteArrayView(block.constData(), count));
    }
}

// A copy that keeps its time is recognized without reading it. Drives that do
// not keep times, or keep the wrong ones, cost a comparison of the contents.
bool sameFile(const fs::path &a, const fs::path &b)
{
    std::error_code error;
    const std::uintmax_t size = fs::file_size(a, error);
    if (error || size != fs::file_size(b, error) || error) return false;
    const fs::file_time_type first = fs::last_write_time(a, error);
    if (error) return false;
    const fs::file_time_type second = fs::last_write_time(b, error);
    if (error) return false;
    if (first - second <= TimeTolerance && second - first <= TimeTolerance) return true;
    QFile one(text(a)), other(text(b));
    if (!one.open(QIODevice::ReadOnly) || !other.open(QIODevice::ReadOnly)) return false;
    const std::optional<QByteArray> digest_a = digest(one);
    return digest_a && digest_a == digest(other);
}

std::uint64_t clusterBytes(const fs::path &folder)
{
#ifdef _WIN32
    DWORD sectors = 0, bytes = 0, unused_free = 0, unused_total = 0;
    const fs::path drive = fs::absolute(folder).root_path();
    if (GetDiskFreeSpaceW(drive.c_str(), &sectors, &bytes, &unused_free, &unused_total))
        return std::uint64_t(sectors) * bytes;
#else
    struct statvfs status {};
    if (statvfs(folder.c_str(), &status) == 0 && status.f_frsize > 0) return status.f_frsize;
#endif
    return 4096;
}

// Whether a file can have a second name there, which copies nothing.
bool sharesFiles(const fs::path &file, const fs::path &folder)
{
    const fs::path probe = folder / (std::string(".aowis-probe") + CopySuffix);
    std::error_code error;
    fs::remove(probe, error);
    fs::create_hard_link(file, probe, error);
    const bool shares = !error;
    fs::remove(probe, error);
    return shares;
}
} // namespace

CacheFolderSize cacheFolderSize(CacheLocationKind kind, const fs::path &root,
                                const std::function<bool()> &canceled)
{
    CacheFolderSize result;
    bool stopped = false;
    result.complete = eachFile(kind, root, [&](const Entry &file, Role file_role)
    {
        if (file_role == Role::Keep)
        {
            ++result.files;
            result.bytes += file.size;
        }
        stopped = canceled && canceled();
        return !stopped;
    }) && !stopped;
    return result;
}

bool cacheFolderHasFiles(CacheLocationKind kind, const fs::path &root)
{
    bool found = false;
    (void)eachFile(kind, root, [&found](const Entry &, Role file_role)
    {
        found = file_role == Role::Keep;
        return !found;
    });
    return found;
}

class CacheMove::Impl
{
public:
    Outcome move(CacheLocation &location, const fs::path &to, bool to_must_exist,
                 const std::function<bool()> &remember)
    {
        const CacheLocationKind kind = location.kind();
        CacheFolderUse source = location.read();
        if (!source) return fail(Problem::CannotRead, {});
        const fs::path from = source->root;
        if (cacheStorageRootsOverlap(from, to)) return fail(Problem::Overlap, message(to));
        if (source->index.usedElsewhere()) return fail(Problem::UsedElsewhere, message(from));
        source.reset();
        std::error_code error;
        const fs::path target_tiles = kind == CacheLocationKind::Terrain ? to / "normalized" : to;
        fs::create_directories(target_tiles, error);
        if (error) return fail(Problem::CannotWrite, message(to));
        if (CacheAccessIndex(target_tiles, true).usedElsewhere()) return fail(Problem::UsedElsewhere, message(to));

        // What is written meanwhile is found by the second pass, and by the
        // third one, during which nobody writes.
        this->remember_copies = true;
        Outcome outcome = count(kind, from, to);
        if (outcome == Outcome::Done) outcome = copyAll(kind, from, to);
        if (outcome == Outcome::Done) outcome = copyAll(kind, from, to);
        if (outcome == Outcome::Done) outcome = pause(location);
        if (outcome != Outcome::Done) return undo(outcome, kind, to);
        {
            const std::unique_ptr<CacheLocation, void (*)(CacheLocation *)> resume(&location,
                [](CacheLocation *paused) { paused->resumeWriting(); });
            outcome = copyAll(kind, from, to);
            if (outcome == Outcome::Done)
            {
                source = location.read();
                // Hints which tiles are used; without them the move is fine, too.
                if (source && source->index.flush()) (void)mergeCacheAccessIndex(source->tiles, target_tiles);
                source.reset();
                // The drive can have disappeared in the last moment.
                if (!fs::is_directory(target_tiles, error)) outcome = fail(Problem::CannotWrite, message(to));
                else if (interrupted()) outcome = Outcome::Canceled;
                else if (!remember()) outcome = fail(Problem::NotSaved, message(to));
            }
            if (outcome == Outcome::Done)
            {
                this->decided.store(true);
                this->former = location.read();
                location.open(to, to_must_exist);
            }
        }
        if (outcome != Outcome::Done) return undo(outcome, kind, to);
        this->copies.clear();
        waitUnused();
        return finish(kind, from, to);
    }

    Outcome finish(CacheLocationKind kind, const fs::path &from, const fs::path &to)
    {
        this->decided.store(true);
        this->remember_copies = false;
        setStage(Stage::Deleting);
        std::error_code error;
        if (cacheStorageRootsOverlap(from, to)) return fail(Problem::Overlap, message(to));
        if (!fs::is_directory(kind == CacheLocationKind::Terrain ? to / "normalized" : to, error))
            return fail(Problem::CannotWrite, message(to));
        const Mapping mapping(kind, from, to);
        Outcome outcome = Outcome::Done;
        fs::path unreadable;
        std::vector<fs::path> markers; // last, because the mapping needs them
        const bool complete = eachFile(kind, from, [&](const Entry &file, Role file_role)
        {
            if (this->stopping.load()) { outcome = Outcome::Canceled; return false; }
            if (isMarker(file)) { markers.push_back(file.path); return true; }
            std::error_code problem;
            // The new folder is in use already: what it has is at least as new.
            if (file_role == Role::Keep && !fs::exists(mapping.target(file.relative), problem))
            {
                outcome = copy(file, mapping.target(file.relative));
                if (outcome == Outcome::Done) outcome = verifyBatch();
                if (outcome != Outcome::Done) return false;
            }
            fs::remove(file.path, problem);
            return true;
        }, &unreadable);
        if (outcome != Outcome::Done) return outcome;
        if (!complete) return fail(Problem::CannotRead, message(unreadable));
        for (const fs::path &marker : markers) fs::remove(marker, error);
        removeOwnFiles(kind, from);
        return Outcome::Done;
    }

    Outcome discard(CacheLocationKind kind, const fs::path &copy)
    {
        setStage(Stage::Deleting);
        (void)eachFile(kind, copy, [this](const Entry &file, Role)
        {
            std::error_code error;
            fs::remove(file.path, error);
            return !this->stopping.load();
        });
        if (this->stopping.load()) return Outcome::Canceled;
        removeOwnFiles(kind, copy);
        return Outcome::Done;
    }

    Outcome clear(CacheLocation &location)
    {
        const CacheLocationKind kind = location.kind();
        CacheFolderUse folder = location.read();
        if (!folder || !folder->present()) return fail(Problem::CannotWrite, {});
        const fs::path root = folder->root;
        const bool must_exist = folder->must_exist;
        if (folder->index.usedElsewhere()) return fail(Problem::UsedElsewhere, message(root));
        folder.reset();
        const Outcome paused = pause(location);
        if (paused != Outcome::Done) return paused;
        setStage(Stage::Deleting);
        std::vector<fs::path> deleted;
        std::vector<fs::path> left;
        {
            const std::unique_ptr<CacheLocation, void (*)(CacheLocation *)> resume(&location,
                [](CacheLocation *paused_location) { paused_location->resumeWriting(); });
            // Out of the way at once; deleting itself can take long.
            for (const fs::path &path : contents(kind, root))
            {
                if (message(path.filename()).starts_with(DeletedPrefix)) { deleted.push_back(path); continue; }
                const fs::path aside = path.parent_path() / (DeletedPrefix + std::to_string(
                    std::chrono::system_clock::now().time_since_epoch().count()) + '-' + std::to_string(deleted.size()));
                std::error_code error;
                fs::rename(path, aside, error);
                if (error) left.push_back(path); // Windows: a file is open
                else deleted.push_back(aside);
            }
            for (const fs::path &path : left)
            {
                std::error_code error;
                fs::remove_all(path, error);
                if (error) (void)fail(Problem::CannotWrite, message(path));
            }
            // Again the same folder: whoever remembered something about it
            // finds out that this no longer holds.
            this->former = location.read();
            location.open(root, must_exist);
        }
        waitUnused();
        for (const fs::path &path : deleted) removeTree(path);
        if (this->stopping.load()) return Outcome::Canceled; // sweep() goes on
        return problem() == Problem::None ? Outcome::Done : Outcome::Failed;
    }

    Outcome sweep(CacheLocationKind kind, const fs::path &root)
    {
        for (const fs::path &path : contents(kind, root))
            if (message(path.filename()).starts_with(DeletedPrefix)) removeTree(path);
        return this->stopping.load() ? Outcome::Canceled : Outcome::Done;
    }

    void cancel() { this->canceling.store(true); }
    void stop() { this->stopping.store(true); }

    Progress progress() const
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        return this->current;
    }
    Problem problem() const
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        return this->current_problem;
    }
    std::string detail() const
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        return this->current_detail;
    }

private:
    // Tiles are filed by provider and by the address they came from. A folder
    // that was used before can have another address of the same provider in
    // first place; then the two stay apart, as they do in one folder.
    class Mapping
    {
    public:
        Mapping(CacheLocationKind kind, const fs::path &from, const fs::path &to) : kind(kind), from(from), to(to) {}

        fs::path target(const fs::path &relative) const
        {
            if (this->kind == CacheLocationKind::Terrain) return this->to / relative;
            const std::string provider = relative.begin()->string();
            std::map<std::string, std::pair<std::string, std::string>>::const_iterator known = this->markers.find(provider);
            if (known == this->markers.end())
                known = this->markers.emplace(provider, std::make_pair(readMarker(this->from / provider),
                                                                      readMarker(this->to / provider))).first;
            const std::string &source = known->second.first;
            const std::string &target = known->second.second;
            if (source.empty() || target.empty() || source == target) return this->to / relative;
            fs::path rest = relative.lexically_relative(provider);
            if (*rest.begin() != "variants")
                return this->to / provider / "variants" / source.substr(0, VariantNameLength) / rest;
            const fs::path variant = *std::next(rest.begin());
            if (variant == target.substr(0, VariantNameLength))
                return this->to / provider / rest.lexically_relative(fs::path("variants") / variant);
            return this->to / relative;
        }

    private:
        const CacheLocationKind kind;
        const fs::path from;
        const fs::path to;
        mutable std::map<std::string, std::pair<std::string, std::string>> markers;
    };

    struct Copy
    {
        fs::path temporary;
        fs::path target;
        QByteArray digest;
        fs::file_time_type time;
        std::uint64_t size = 0;
    };

    static bool isMarker(const Entry &file) { return file.path.filename() == SourceMarker; }
    bool interrupted() const { return this->stopping.load() || (this->canceling.load() && !this->decided.load()); }

    Outcome fail(Problem problem, const std::string &detail)
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        this->current_problem = problem;
        this->current_detail = detail;
        return Outcome::Failed;
    }

    void setStage(Stage stage)
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        this->current.stage = stage;
    }

    void advance(std::uint64_t files, std::uint64_t bytes)
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        this->current.files_done += files;
        this->current.bytes_done += bytes;
        // Files that were added since they were counted.
        this->current.files_total = std::max(this->current.files_total, this->current.files_done);
        this->current.bytes_total = std::max(this->current.bytes_total, this->current.bytes_done);
    }

    Outcome count(CacheLocationKind kind, const fs::path &from, const fs::path &to)
    {
        setStage(Stage::Counting);
        const std::uint64_t cluster = clusterBytes(to);
        std::uint64_t files = 0, bytes = 0, occupied = 0;
        std::optional<bool> shares;
        fs::path unreadable;
        const bool complete = eachFile(kind, from, [&](const Entry &file, Role file_role)
        {
            if (file_role != Role::Keep) return !interrupted();
            if (!shares) shares = sharesFiles(file.path, to);
            ++files;
            bytes += file.size;
            occupied += (file.size + cluster - 1) / cluster * cluster;
            return !interrupted();
        }, &unreadable);
        if (interrupted()) return Outcome::Canceled;
        if (!complete) return fail(Problem::CannotRead, message(unreadable));
        this->share = shares.value_or(false);
        {
            std::lock_guard<std::mutex> lock(this->mutex);
            this->current.files_total = files;
            this->current.bytes_total = bytes;
        }
        if (this->share) return Outcome::Done;
        std::error_code error;
        const fs::space_info space = fs::space(to, error);
        if (error) return fail(Problem::CannotWrite, message(to));
        // What an earlier attempt left there does not need space again.
        const std::uint64_t present = cacheFolderSize(kind, to, [this] { return interrupted(); }).bytes;
        const std::uint64_t needed = occupied - std::min(occupied, present) + cacheMinimumFreeBytes();
        if (interrupted()) return Outcome::Canceled;
        return space.available >= needed ? Outcome::Done
            : fail(Problem::NoSpace, std::to_string(needed - space.available));
    }

    Outcome copyAll(CacheLocationKind kind, const fs::path &from, const fs::path &to)
    {
        setStage(Stage::Copying);
        const Mapping mapping(kind, from, to);
        Outcome outcome = Outcome::Done;
        fs::path unreadable;
        const bool complete = eachFile(kind, from, [&](const Entry &file, Role file_role)
        {
            if (interrupted()) { outcome = Outcome::Canceled; return false; }
            if (file_role != Role::Keep) return true;
            const fs::path target = mapping.target(file.relative);
            std::error_code error;
            // Whose tiles these are must not change below files that are there.
            if (isMarker(file) ? !readMarker(target.parent_path()).empty()
                               : fs::exists(target, error) && sameFile(file.path, target))
            {
                if (this->first_pass) advance(1, file.size);
                return true;
            }
            outcome = copy(file, target);
            if (outcome == Outcome::Done && (this->batch.size() >= BatchFiles || this->batch_bytes >= BatchBytes))
                outcome = verifyBatch();
            return outcome == Outcome::Done;
        }, &unreadable);
        if (outcome == Outcome::Done && !complete) outcome = fail(Problem::CannotRead, message(unreadable));
        if (outcome == Outcome::Done) outcome = verifyBatch();
        this->first_pass = false;
        return outcome;
    }

    bool prepareFolder(const fs::path &folder)
    {
        if (folder == this->prepared) return true;
        std::error_code error;
        fs::create_directories(folder, error);
        if (error) return false;
        this->prepared = folder;
        return true;
    }

    Outcome copy(const Entry &file, const fs::path &target)
    {
        if (!prepareFolder(target.parent_path())) return fail(Problem::CannotWrite, message(target.parent_path()));
        Copy written;
        written.target = target;
        written.temporary = target;
        written.temporary += CopySuffix;
        std::error_code error;
        fs::remove(written.temporary, error);
        written.time = fs::last_write_time(file.path, error);
        if (error) return missingOrFailed(file.path);
        if (this->share)
        {
            fs::create_hard_link(file.path, written.temporary, error);
            if (!error) fs::rename(written.temporary, target, error);
            if (error)
            {
                fs::remove(written.temporary, error);
                return stillThere(file.path) ? fail(Problem::CannotWrite, message(target)) : Outcome::Done;
            }
            remember(target);
            advance(1, file.size);
            return Outcome::Done;
        }
        QFile input(text(file.path));
        if (!input.open(QIODevice::ReadOnly)) return missingOrFailed(file.path);
        QFile output(text(written.temporary));
        if (!output.open(QIODevice::WriteOnly | QIODevice::Unbuffered))
            return fail(Problem::CannotWrite, message(target));
        // Listed at once, so that it is deleted whatever happens next.
        this->batch.push_back(written);
        Copy &entry = this->batch.back();
        QCryptographicHash hash(QCryptographicHash::Sha256);
        this->block.resize(CopyBlockBytes);
        for (;;)
        {
            if (interrupted()) return Outcome::Canceled;
            const qint64 count = input.read(this->block.data(), this->block.size());
            if (count < 0) return fail(Problem::CannotRead, message(file.path));
            if (count == 0) break;
            hash.addData(QByteArrayView(this->block.constData(), count));
            if (output.write(this->block.constData(), count) != count)
                return fail(Problem::CannotWrite, message(target));
            entry.size += std::uint64_t(count);
            advance(0, std::uint64_t(count));
        }
        entry.digest = hash.result();
#ifndef __linux__
        if (entry.size >= WriteThroughBytes && !writeThrough(output))
            return fail(Problem::CannotWrite, message(target));
#endif
        this->batch_bytes += entry.size;
        return Outcome::Done;
    }

    static bool writeThrough(QFile &file)
    {
#ifdef _WIN32
        return FlushFileBuffers(reinterpret_cast<HANDLE>(_get_osfhandle(file.handle()))) != 0;
#elif defined(__linux__)
        // All files of the drive at once.
        return syncfs(file.handle()) == 0;
#else
        return fsync(file.handle()) == 0;
#endif
    }

    Outcome verifyBatch()
    {
        if (this->batch.empty()) return Outcome::Done;
#ifdef __linux__
        {
            QFile last(text(this->batch.back().temporary));
            if (!last.open(QIODevice::ReadOnly) || !writeThrough(last))
                return fail(Problem::CannotWrite, message(this->batch.back().target));
        }
#endif
        for (const Copy &written : this->batch)
        {
            if (interrupted()) return Outcome::Canceled;
            {
                QFile file(text(written.temporary));
                if (!file.open(QIODevice::ReadOnly | QIODevice::Unbuffered))
                    return fail(Problem::CannotWrite, message(written.target));
#ifdef POSIX_FADV_DONTNEED
                // Read what the drive has, not what memory still remembers.
                (void)posix_fadvise(file.handle(), 0, 0, POSIX_FADV_DONTNEED);
#endif
                const std::optional<QByteArray> found = digest(file);
                if (!found || *found != written.digest) return fail(Problem::Damaged, message(written.target));
            }
            std::error_code error;
            fs::last_write_time(written.temporary, written.time, error);
            error.clear();
            fs::rename(written.temporary, written.target, error);
            if (error) return fail(Problem::CannotWrite, message(written.target));
            remember(written.target);
            advance(1, 0);
        }
        this->batch.clear();
        this->batch_bytes = 0;
        return Outcome::Done;
    }

    static bool stillThere(const fs::path &file)
    {
        std::error_code error;
        return fs::exists(file, error) || error;
    }

    // Tiles come and go while they are copied.
    Outcome missingOrFailed(const fs::path &file)
    {
        return stillThere(file) ? fail(Problem::CannotRead, message(file)) : Outcome::Done;
    }

    // One text instead of a list: there can be millions.
    void remember(const fs::path &target)
    {
        if (!this->remember_copies) return;
        const std::u8string name = target.u8string();
        this->copies.append(reinterpret_cast<const char *>(name.data()), name.size());
        this->copies += '\0';
    }

    Outcome undo(Outcome outcome, CacheLocationKind kind, const fs::path &to)
    {
        if (this->stopping.load()) return outcome; // discard() does it next time
        setStage(Stage::Deleting);
        std::error_code error;
        for (const Copy &written : this->batch) fs::remove(written.temporary, error);
        for (std::size_t begin = 0; begin < this->copies.size() && !this->stopping.load();)
        {
            const std::size_t end = this->copies.find('\0', begin);
            fs::remove(fs::path(std::u8string(this->copies.begin() + std::ptrdiff_t(begin),
                                              this->copies.begin() + std::ptrdiff_t(end))), error);
            begin = end + 1;
        }
        if (cacheFolderHasFiles(kind, to)) removeEmptyFolders(to, false);
        else removeOwnFiles(kind, to);
        return outcome;
    }

    // Downloads of terrain can take minutes. Meanwhile others may go on, so this
    // waits for a gap between downloads first, and insists only later.
    Outcome pause(CacheLocation &location)
    {
        setStage(Stage::Waiting);
        for (const int seconds : {10, 10, 20, 30, 0})
        {
            const std::chrono::steady_clock::time_point until =
                std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
            if (location.pauseWriting([this, seconds, until]
            {
                return interrupted() || (seconds > 0 && std::chrono::steady_clock::now() >= until);
            })) return Outcome::Done;
            for (int step = 0; step < 50 && !interrupted(); ++step)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (interrupted()) break;
        }
        return Outcome::Canceled;
    }

    // Until nobody reads files of the former folder any more.
    void waitUnused()
    {
        const std::weak_ptr<const CacheFolder> watched = std::exchange(this->former, {});
        while (!watched.expired() && !this->stopping.load())
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    // What clear() deletes.
    static std::vector<fs::path> contents(CacheLocationKind kind, const fs::path &root)
    {
        std::vector<fs::path> folders;
        if (kind == CacheLocationKind::Raster) folders = {root};
        else folders = {root / "normalized", root / "providers"};
        std::vector<fs::path> result;
        for (const fs::path &folder : folders)
        {
            std::error_code error;
            for (fs::directory_iterator entry(folder, error), end; !error && entry != end; entry.increment(error))
            {
                const std::string name = message(entry->path().filename());
                std::error_code gone;
                if (!fs::is_directory(entry->symlink_status(gone)) || gone || name == ProviderCatalogs ||
                    (name.starts_with('.') && !name.starts_with(DeletedPrefix))) continue;
                result.push_back(entry->path());
            }
        }
        return result;
    }

    void removeTree(const fs::path &path)
    {
        std::error_code error;
        std::vector<fs::path> folders{path};
        while (!folders.empty() && !this->stopping.load())
        {
            const fs::path folder = std::move(folders.back());
            folders.pop_back();
            for (fs::directory_iterator entry(folder, error), end; !error && entry != end; entry.increment(error))
            {
                std::error_code gone;
                if (fs::is_directory(entry->symlink_status(gone)) && !gone) folders.push_back(entry->path());
                else fs::remove(entry->path(), gone);
                if (this->stopping.load()) return;
            }
            error.clear();
        }
        if (!this->stopping.load()) fs::remove_all(path, error);
    }

    // The access index and its locks, once no tile is left that they are about.
    void removeOwnFiles(CacheLocationKind kind, const fs::path &root)
    {
        const fs::path tiles = kind == CacheLocationKind::Terrain ? root / "normalized" : root;
        std::error_code error;
        if (fs::is_directory(tiles, error) && !CacheAccessIndex(tiles, true).usedElsewhere())
            for (const char *name : {".aowis-cache-access-v1.sqlite3", ".aowis-cache-access-v1.sqlite3-journal",
                                     ".aowis-cache-owners-v1.lock", ".aowis-cache-cleanup-v1.lock"})
                fs::remove(tiles / name, error);
        removeEmptyFolders(root, false);
    }

    mutable std::mutex mutex;
    Progress current;
    Problem current_problem = Problem::None;
    std::string current_detail;
    std::atomic_bool canceling{false};
    std::atomic_bool stopping{false};
    std::atomic_bool decided{false};

    bool share = false;
    bool first_pass = true;
    bool remember_copies = false;
    std::string copies;
    std::vector<Copy> batch;
    std::uint64_t batch_bytes = 0;
    QByteArray block;
    fs::path prepared;
    CacheFolderUse former;
};

CacheMove::CacheMove() : impl(std::make_unique<Impl>()) {}
CacheMove::~CacheMove() = default;
CacheMove::Outcome CacheMove::move(CacheLocation &location, const fs::path &to, bool to_must_exist,
                                   const std::function<bool()> &remember)
{ return this->impl->move(location, to, to_must_exist, remember); }
CacheMove::Outcome CacheMove::finish(CacheLocationKind kind, const fs::path &from, const fs::path &to)
{ return this->impl->finish(kind, from, to); }
CacheMove::Outcome CacheMove::discard(CacheLocationKind kind, const fs::path &copy)
{ return this->impl->discard(kind, copy); }
CacheMove::Outcome CacheMove::clear(CacheLocation &location) { return this->impl->clear(location); }
CacheMove::Outcome CacheMove::sweep(CacheLocationKind kind, const fs::path &root)
{ return this->impl->sweep(kind, root); }
void CacheMove::cancel() { this->impl->cancel(); }
void CacheMove::stop() { this->impl->stop(); }
CacheMove::Progress CacheMove::progress() const { return this->impl->progress(); }
CacheMove::Problem CacheMove::problem() const { return this->impl->problem(); }
std::string CacheMove::detail() const { return this->impl->detail(); }

} // namespace Aowis::Map
