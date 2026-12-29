#include <aowis/map/cache_location.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <utility>

namespace Aowis::Map
{
namespace
{
constexpr std::chrono::milliseconds GiveUpInterval(50);

// Native terrain sources are never deleted because of a limit.
CacheStorageKind limitedKind(CacheLocationKind kind)
{
    return kind == CacheLocationKind::Raster ? CacheStorageKind::Raster : CacheStorageKind::NormalizedTerrain;
}
}

CacheFolder::CacheFolder(CacheLocationKind kind, const std::filesystem::path &root, bool must_exist,
                         std::uint64_t id)
    : root(root), tiles(kind == CacheLocationKind::Terrain ? root / "normalized" : root),
      must_exist(must_exist), id(id), index(this->tiles, must_exist)
{
}

bool CacheFolder::present() const
{
    std::error_code error;
    return !this->must_exist || std::filesystem::is_directory(this->tiles, error);
}

struct CacheLocation::State
{
    explicit State(CacheLocationKind kind) : kind(kind) {}

    const CacheLocationKind kind;
    std::mutex mutex;
    std::condition_variable changed;
    CacheFolderUse folder;
    std::string closed_reason;
    CacheStoragePolicy policy;
    std::uint64_t next_id = 1;
    std::size_t writers = 0;
    bool paused = false;

    // Called with the mutex held.
    static CacheFolderUse writer(const std::shared_ptr<State> &state)
    {
        if (!state->folder) return {};
        ++state->writers;
        const CacheFolder *const folder = state->folder.get();
        return CacheFolderUse(folder, [state, held = state->folder](const CacheFolder *) mutable
        {
            held.reset();
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                --state->writers;
            }
            state->changed.notify_all();
        });
    }
};

CacheLocation::CacheLocation(CacheLocationKind kind) : state(std::make_shared<State>(kind)) {}
CacheLocation::~CacheLocation() = default;

CacheLocationKind CacheLocation::kind() const
{
    return this->state->kind;
}

CacheFolderUse CacheLocation::read() const
{
    std::lock_guard<std::mutex> lock(this->state->mutex);
    return this->state->folder;
}

CacheFolderUse CacheLocation::write() const
{
    std::unique_lock<std::mutex> lock(this->state->mutex);
    this->state->changed.wait(lock, [this] { return !this->state->paused; });
    return State::writer(this->state);
}

CacheFolderUse CacheLocation::tryWrite() const
{
    std::lock_guard<std::mutex> lock(this->state->mutex);
    return this->state->paused ? CacheFolderUse() : State::writer(this->state);
}

void CacheLocation::open(const std::filesystem::path &root, bool must_exist)
{
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(this->state->mutex);
        id = this->state->next_id++;
    }
    // Outside the lock, as is the end of the former folder: both use the disk.
    const std::shared_ptr<CacheFolder> opened =
        std::make_shared<CacheFolder>(this->state->kind, root, must_exist, id);
    CacheFolderUse former = opened;
    CacheStoragePolicy policy;
    {
        std::lock_guard<std::mutex> lock(this->state->mutex);
        this->state->folder.swap(former);
        this->state->closed_reason.clear();
        policy = this->state->policy;
    }
    // Afterwards, so that a policy that is set at the same time is not missed.
    if (policy.maximum_bytes != 0)
        opened->index.setStoragePolicy(limitedKind(this->state->kind), policy);
}

void CacheLocation::close(const std::string &reason)
{
    CacheFolderUse former;
    std::lock_guard<std::mutex> lock(this->state->mutex);
    this->state->folder.swap(former);
    this->state->closed_reason = reason;
}

std::string CacheLocation::closedReason() const
{
    std::lock_guard<std::mutex> lock(this->state->mutex);
    return this->state->closed_reason;
}

bool CacheLocation::setStoragePolicy(const CacheStoragePolicy &policy)
{
    CacheFolderUse folder;
    CacheStoragePolicy former;
    {
        std::lock_guard<std::mutex> lock(this->state->mutex);
        folder = this->state->folder;
        former = std::exchange(this->state->policy, policy);
    }
    if (!folder || folder->index.setStoragePolicy(limitedKind(this->state->kind), policy))
        return true;
    std::lock_guard<std::mutex> lock(this->state->mutex);
    this->state->policy = former;
    return false;
}

bool CacheLocation::pauseWriting(const std::function<bool()> &give_up)
{
    std::unique_lock<std::mutex> lock(this->state->mutex);
    this->state->paused = true;
    while (this->state->writers > 0)
    {
        this->state->changed.wait_for(lock, GiveUpInterval);
        if (this->state->writers == 0) break;
        lock.unlock();
        const bool stop = give_up && give_up();
        lock.lock();
        if (!stop) continue;
        this->state->paused = false;
        lock.unlock();
        this->state->changed.notify_all();
        return false;
    }
    return true;
}

void CacheLocation::resumeWriting()
{
    {
        std::lock_guard<std::mutex> lock(this->state->mutex);
        this->state->paused = false;
    }
    this->state->changed.notify_all();
}

} // namespace Aowis::Map
