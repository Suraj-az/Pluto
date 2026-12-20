#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

namespace glimpse::storage {

class VideoWork;

enum class CacheAction { Inspect, ApplyLimit, ClearAll, ClearModels, ClearVideo };
struct CacheInfo {
    uint64_t models=0, video=0, limit=0, freed=0;
    unsigned skipped=0, removed=0, batches=0;
    bool unavailable=false, blocked=false;
    uint64_t Used() const { return models+video; }
};

// All calls run on workers. The explicit root lets tests exercise the real
// locking and eviction paths without touching the user's caches.
class CacheStore {
public:
    using Notify = bool (*)();
    CacheStore(std::wstring root,uint64_t limit,Notify notify=nullptr)
        : root_(std::move(root)),limit_(limit),notify_(notify) {}
    CacheInfo Manage(CacheAction action=CacheAction::Inspect) const;
    bool Shader(const std::wstring& target,const void* data,uint32_t size) const;
    std::shared_ptr<VideoWork> StartVideoWork() const;
    // Moves a completed conversion and optional camera. A declined admission
    // leaves the source available for the current preview.
    bool Scene(const std::wstring& target,const std::wstring& source) const;
private:
    std::wstring root_;
    uint64_t limit_;
    Notify notify_;
};

// mpv can only write directly to a directory. Give it private working
// files, then admit finished shaders through the same budget as 3D.
class VideoWork {
public:
    virtual ~VideoWork() = default;
    virtual const std::wstring& Path() const = 0;
    virtual void Collect() = 0;
};

// Only incomplete conversions whose owner no longer holds its marker.
void SweepSceneWork(const std::wstring& root);

} // namespace glimpse::storage
