// Cache writers and cleaners in all processes serialize on one open file.
// Admission, eviction and publication share that lease. Windows drops it
// after a crash, so there is no long-lived reservation to recover.
#include "core/storage_cache.h"
#include <windows.h>
#include <algorithm>
#include <mutex>
#include <cwchar>
#include <vector>
#include <string_view>

namespace glimpse::storage {
namespace {
using U64=uint64_t;
struct File {
    HANDLE h=INVALID_HANDLE_VALUE;
    File()=default;
    File(const File&)=delete;
    ~File() { if (ok()) CloseHandle(h); }
    bool ok() const { return h!=INVALID_HANDLE_VALUE; }
    bool regular(U64* bytes=nullptr) const {
        BY_HANDLE_FILE_INFORMATION i{};
        if (!ok() || !GetFileInformationByHandle(h,&i) || i.nNumberOfLinks!=1 ||
            (i.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT))) return false;
        if (bytes) *bytes=(U64(i.nFileSizeHigh)<<32)|i.nFileSizeLow;
        return true;
    }
    bool pin(const std::wstring& path) {
        h=CreateFileW(path.c_str(),FILE_READ_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,
            OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
        FILE_ATTRIBUTE_TAG_INFO t{};
        return ok() && GetFileInformationByHandleEx(h,FileAttributeTagInfo,&t,sizeof(t)) &&
            (t.FileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT))==FILE_ATTRIBUTE_DIRECTORY;
    }
    bool drop() {
        FILE_DISPOSITION_INFO disposition{TRUE};
        return SetFileInformationByHandle(h,FileDispositionInfo,&disposition,sizeof disposition)!=FALSE;
    }
};

constexpr int Scenes=0, Shaders=1, Video=2;
constexpr const wchar_t* dirs[]={L"\\blend-cache",L"\\shader-cache",L"\\mpv-cache"};
bool Hex(std::wstring_view name) {
    return name.size()==16 && name.find_first_not_of(L"0123456789abcdefABCDEF")==name.npos;
}
bool Owned(int i,std::wstring_view name) {
    if (i==Video) {
        if (name.starts_with(L"shader_")) return Hex(name.substr(7));
        if (name.starts_with(L"icc_")) return Hex(name.substr(4));
        return name.size()==64 && name.find_first_not_of(L"0123456789abcdefABCDEF")==name.npos;
    }
    return name.size()==20 && Hex(name.substr(0,16)) &&
        (i==Scenes?(name.ends_with(L".glb") || name.ends_with(L".cam")):name.ends_with(L".cso"));
}
std::wstring Camera(const std::wstring& path) { return path.substr(0,path.size()-4)+L".cam"; }
bool Missing() {
    auto e=GetLastError();
    return e==ERROR_FILE_NOT_FOUND || e==ERROR_PATH_NOT_FOUND;
}
struct Record {
    uint32_t magic=0x31434c50, warned=0;
    U64 limit=0;
};
struct Entry {
    U64 age, bytes;
    int type;
    std::wstring name;
    U64 cam=0;
    bool paired=false;
};

class Transaction {
public:
    CacheInfo info;
    explicit Transaction(const std::wstring& root,U64 limit,CacheStore::Notify notify)
        : notify_(notify) {
        info.limit=limit;
        info.unavailable=true;
        if (!limit || !parent_.pin(root)) return;
        const auto lock=root+L"\\.cache-budget";
        for (int n=0;n<25;++n) {
            lease_.h=CreateFileW(lock.c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,
                                 FILE_ATTRIBUTE_HIDDEN|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
            if (lease_.ok()) break;
            if (GetLastError()!=ERROR_SHARING_VIOLATION) return;
            Sleep(4);
        }
        U64 length=0;
        if (!lease_.regular(&length) || length>sizeof(Record)) return;
        DWORD got=0;
        if (length==sizeof(Record) && ReadFile(lease_.h,&last_,sizeof(last_),&got,nullptr) &&
            got==sizeof(last_) && last_.magic==Record{}.magic && last_.limit && last_.limit<=(100000ull<<20)) {
            info.limit=last_.limit;
            warned_=last_.warned!=0;
        } else last_={};
        for (int i=0;i<3;++i) {
            paths_[i]=root+dirs[i];
            if (!pins_[i].pin(paths_[i])) {
                if (pins_[i].ok() || !Missing()) return;
                continue;
            }
            if (!Scan(i)) return;
        }
        info.unavailable=false;
    }
    bool SetLimit(U64 limit) {
        if (info.limit!=limit) warned_=false;
        info.limit=limit;
        return Save();
    }
    void Finish() {
        if (info.unavailable) return;
        if (info.Used()<info.limit*9/10) warned_=false;
        if (!warned_ && info.Used()>=info.limit-info.limit/20 && notify_) warned_=notify_();
        if (!Save()) info.unavailable=true;
    }
    bool Prepare(int i,const std::wstring& target) {
        auto prefix=paths_[i]+L"\\";
        if (info.unavailable || !target.starts_with(prefix) ||
            !Owned(i,std::wstring_view(target).substr(prefix.size())) ||
            (i==Scenes && !target.ends_with(L".glb"))) return false;
        if (!pins_[i].ok() && (!CreateDirectoryW(paths_[i].c_str(),nullptr) || !pins_[i].pin(paths_[i]))) return false;
        // Never replace a reader's file. An existing conversion can be reused.
        return GetFileAttributesW(target.c_str())==INVALID_FILE_ATTRIBUTES && Missing();
    }
    bool Trim(CacheAction action,U64 incoming=0) {
        if (info.unavailable || incoming>info.limit) return false;
        const bool clear=action==CacheAction::ClearAll || action==CacheAction::ClearVideo || action==CacheAction::ClearModels;
        if (!clear && info.Used()+incoming<info.limit) return true;
        // Keep some headroom and avoid repeatedly purging a hot cache for
        // a single oversized render. It can still be opened as working data.
        const U64 low=info.limit*9/10;
        if (incoming>low && info.Used()+incoming>=info.limit) return false;
        std::sort(entries_.begin(),entries_.end(),[](const Entry& a,const Entry& b){
            return a.age!=b.age?a.age<b.age:a.name<b.name;
        });
        unsigned batch=0;
        for (const Entry& e:entries_) {
            if (!clear && info.Used()+incoming<=low) break;
            if ((action==CacheAction::ClearVideo && e.type!=Video) ||
                (action==CacheAction::ClearModels && e.type==Video)) continue;
            if (e.name.empty()) continue;
            if (!batch) ++info.batches;
            if (!Evict(e)) ++info.skipped;
            if (++batch==32) { SwitchToThread(); batch=0; }
        }
        info.blocked=info.Used()+incoming>=info.limit;
        return !info.blocked;
    }
private:
    CacheStore::Notify notify_;
    File parent_,lease_,pins_[3];
    Record last_;
    bool warned_=false;
    std::wstring paths_[3];
    std::vector<Entry> entries_;
    bool Save() {
        if (last_.limit==info.limit && bool(last_.warned)==warned_) return true;
        Record value;
        value.limit=info.limit;
        value.warned=warned_;
        DWORD n=0;
        if (SetFilePointer(lease_.h,0,nullptr,FILE_BEGIN)!=0 ||
            !WriteFile(lease_.h,&value,sizeof(value),&n,nullptr) || n!=sizeof(value)) return false;
        last_=value;
        return true;
    }
    bool Scan(int i) {
        WIN32_FIND_DATAW fd{};
        HANDLE find=FindFirstFileExW((paths_[i]+L"\\*").c_str(),FindExInfoBasic,&fd,FindExSearchNameMatch,nullptr,FIND_FIRST_EX_LARGE_FETCH);
        if (find==INVALID_HANDLE_VALUE) return Missing();
        do {
            if (fd.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)) continue;
            std::wstring_view name=fd.cFileName;
            if (!Owned(i,name)) continue;
            U64 bytes=(U64(fd.nFileSizeHigh)<<32)|fd.nFileSizeLow;
            auto age=(U64(fd.ftLastWriteTime.dwHighDateTime)<<32)|fd.ftLastWriteTime.dwLowDateTime;
            (i==Video?info.video:info.models)+=bytes;
            entries_.push_back({age,bytes,i,std::wstring(name)});
        } while (FindNextFileW(find,&fd));
        auto err=GetLastError();
        FindClose(find);
        if (err!=ERROR_NO_MORE_FILES) return false;
        if (i==Scenes) {
            // Group a camera with its GLB. Pinning the scene protects both.
            std::sort(entries_.begin(),entries_.end(),[](auto& a,auto& b){ return a.name<b.name; });
            for (size_t k=1;k<entries_.size();++k) {
                auto& prev=entries_[k-1]; auto& cur=entries_[k];
                if (cur.name.ends_with(L".glb") && prev.name==Camera(cur.name)) {
                    cur.cam=prev.bytes;
                    cur.paired=true;
                    prev.name.clear();
                }
            }
        }
        return true;
    }
    bool Evict(const Entry& e) {
        if (e.name.empty()) return true;
        std::wstring path=paths_[e.type]+L"\\"+e.name;
        auto acquire=[](File& f,const std::wstring& p,U64 bytes) {
            f.h=CreateFileW(p.c_str(),DELETE|FILE_READ_ATTRIBUTES,0,nullptr,OPEN_EXISTING,
                            FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
            U64 actual=0;
            return f.regular(&actual) && actual==bytes;
        };
        File main,cam;
        if (!acquire(main,path,e.bytes) || (e.paired && !acquire(cam,Camera(path),e.cam))) return false;
        auto& total=e.type==Video?info.video:info.models;
        if (e.paired) {
            if (!cam.drop()) return false;
            ++info.removed; total-=e.cam; info.freed+=e.cam;
        }
        if (!main.drop()) return false;
        ++info.removed; total-=e.bytes; info.freed+=e.bytes;
        return true;
    }
};
} // namespace

CacheInfo CacheStore::Manage(CacheAction action) const {
    Transaction tx(root_,limit_,notify_);
    if (tx.info.unavailable) return tx.info;
    if (action==CacheAction::ApplyLimit && !tx.SetLimit(limit_)) tx.info.unavailable=true;
    if (action!=CacheAction::Inspect) tx.Trim(action);
    tx.Finish();
    return tx.info;
}

bool CacheStore::Shader(const std::wstring& target,const void* data,uint32_t size) const {
    if (!data || !size || size>(4u<<20)) return false;
    Transaction tx(root_,limit_,notify_);
    const int type=target.starts_with(root_+dirs[Video]+L"\\shader_")?Video:Shaders;
    if (!tx.Prepare(type,target)) return false;
    ULARGE_INTEGER free{};
    if (!GetDiskFreeSpaceExW(root_.c_str(),&free,nullptr,nullptr) || free.QuadPart<size) return false;
    bool stored=false;
    if (tx.Trim(CacheAction::ApplyLimit,size)) {
        File file;
        file.h=CreateFileW(target.c_str(),GENERIC_WRITE|DELETE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
        if (file.ok()) {
            DWORD n=0;
            stored=WriteFile(file.h,data,size,&n,nullptr) && n==size;
            if (stored) (type==Video?tx.info.video:tx.info.models)+=size;
            else file.drop();
        }
    }
    tx.Finish();
    return stored;
}

bool CacheStore::Scene(const std::wstring& target,const std::wstring& source) const {
    if (!source.ends_with(L".glb")) return false;
    Transaction tx(root_,limit_,notify_);
    if (!tx.Prepare(Scenes,target)) return false;
    const auto camera=Camera(source),newCamera=Camera(target);
    auto open=[](const std::wstring& name,File& f) {
        f.h=CreateFileW(name.c_str(),FILE_READ_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,
                        FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    };
    File scene,cam;
    U64 bytes=0,extra=0;
    open(source,scene);
    if (!scene.regular(&bytes) || !bytes || bytes>tx.info.limit) return false;
    open(camera,cam);
    if (cam.ok()?(!cam.regular(&extra) || extra>4096):!Missing()) return false;
    if (GetFileAttributesW(newCamera.c_str())!=INVALID_FILE_ATTRIBUTES || !Missing()) return false;
    bool stored=false;
    if (tx.Trim(CacheAction::ApplyLimit,bytes+extra)) {
        // The scene is published last, so a reader never opens a partial GLB.
        if (!cam.ok() || MoveFileExW(camera.c_str(),newCamera.c_str(),0)) {
            stored=MoveFileExW(source.c_str(),target.c_str(),0)!=FALSE;
            if (stored) tx.info.models+=bytes+extra;
            else if (cam.ok()) MoveFileExW(newCamera.c_str(),camera.c_str(),0);
        }
    }
    tx.Finish();
    return stored;
}

namespace {
// A live player pins its directory without FILE_SHARE_DELETE. Only another
// directory with our marker and no player can be swept after a process exit.
struct PlaybackWork final : VideoWork {
    CacheStore store;
    std::wstring root, path;
    File parent, folder;
    std::mutex mutex;
    std::vector<std::wstring> seen;
    explicit PlaybackWork(const CacheStore& cache,const std::wstring& base) : store(cache),root(base) {}
    const std::wstring& Path() const override { return path; }
    static bool Lock(File& file,const std::wstring& dir) {
        file.h=CreateFileW(dir.c_str(),FILE_READ_ATTRIBUTES|DELETE,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,
                           OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
        FILE_ATTRIBUTE_TAG_INFO attr{};
        return file.ok() && GetFileInformationByHandleEx(file.h,FileAttributeTagInfo,&attr,sizeof attr) &&
               (attr.FileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT))==FILE_ATTRIBUTE_DIRECTORY;
    }
    template<class F> static void Each(const std::wstring& pattern,F visit) {
        WIN32_FIND_DATAW fd{};
        HANDLE find=FindFirstFileExW(pattern.c_str(),FindExInfoBasic,&fd,FindExSearchNameMatch,nullptr,0);
        if (find==INVALID_HANDLE_VALUE) return;
        do {
            if (!(fd.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT) && !visit(std::wstring(fd.cFileName))) break;
        } while (FindNextFileW(find,&fd));
        FindClose(find);
    }
    static void Remove(const std::wstring& dir,File& pin) {
        File mark;
        mark.h=CreateFileW((dir+L"\\.pluto-player").c_str(),DELETE|FILE_READ_ATTRIBUTES,0,nullptr,OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
        U64 n=0;
        if (!mark.regular(&n) || n) return;
        bool clean=true;
        Each(dir+L"\\shader_*",[&](const std::wstring& name) {
            if (!Owned(Video,name)) return true;
            File f;
            f.h=CreateFileW((dir+L"\\"+name).c_str(),DELETE|FILE_READ_ATTRIBUTES,0,nullptr,OPEN_EXISTING,
                            FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
            if (!f.regular() || !f.drop()) clean=false;
            return true;
        });
        if (clean && mark.drop()) {
            CloseHandle(mark.h);
            mark.h=INVALID_HANDLE_VALUE;
            pin.drop(); // Windows refuses to delete a non-empty directory.
        }
    }
    ~PlaybackWork() override { if (!path.empty()) Remove(path,folder); }

    bool Start() {
        if (!parent.pin(root)) return false;
        const std::wstring prefix=L"mpv-work-";
        Each(root+L"\\"+prefix+L"*",[&](const std::wstring& name) {
            File stale;
            auto dir=root+L"\\"+name;
            if (name.starts_with(prefix) && Hex(std::wstring_view(name).substr(prefix.size())) && Lock(stale,dir))
                Remove(dir,stale);
            return true;
        });
        wchar_t id[32]{};
        swprintf_s(id,L"%08x%08x",unsigned(GetCurrentProcessId()),unsigned(GetTickCount64()) ^ unsigned(reinterpret_cast<uintptr_t>(this)));
        auto dir=root+L"\\"+prefix+id;
        if (!CreateDirectoryW(dir.c_str(),nullptr) || !Lock(folder,dir)) return false;
        File marker;
        marker.h=CreateFileW((dir+L"\\.pluto-player").c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_HIDDEN,nullptr);
        if (!marker.ok()) { folder.drop(); return false; }
        path=dir;
        File cache;
        if (cache.pin(root+dirs[Video])) Transfer(true);
        return true;
    }
    void Collect() override {
        std::unique_lock guard(mutex,std::try_to_lock);
        if (guard) Transfer(false);
    }
    void Transfer(bool seed) {
        const auto cache=root+dirs[Video];
        const auto from=seed?cache:path;
        // Bound first-frame I/O even if a legacy directory has thousands of files.
        U64 remaining=1u<<20;
        unsigned examined=0;
        Each(from+L"\\shader_*",[&](const std::wstring& name) {
            if (++examined>128 || !remaining || seen.size()>=64) return false;
            if (!Owned(Video,name) || std::find(seen.begin(),seen.end(),name)!=seen.end()) return true;
            File src;
            src.h=CreateFileW((from+L"\\"+name).c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,
                              OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
            U64 length=0;
            if (!src.regular(&length) || !length || length>remaining || length>(256u<<10)) return true;
            remaining-=length;
            std::vector<char> bytes(static_cast<size_t>(length));
            DWORD n=0;
            if (!ReadFile(src.h,bytes.data(),DWORD(length),&n,nullptr) || n!=length) return true;
            if (seed) {
                File copy;
                copy.h=CreateFileW((path+L"\\"+name).c_str(),GENERIC_WRITE|DELETE,0,nullptr,CREATE_NEW,
                                   FILE_ATTRIBUTE_TEMPORARY,nullptr);
                if (!copy.ok()) return true;
                if (!WriteFile(copy.h,bytes.data(),DWORD(length),&n,nullptr) || n!=length) {
                    copy.drop();
                    return true;
                }
            } else {
                store.Shader(cache+L"\\"+name,bytes.data(),DWORD(length));
            }
            // A later Clear must not republish previously seen shaders.
            seen.push_back(name);
            return true;
        });
    }
};
} // namespace

std::shared_ptr<VideoWork> CacheStore::StartVideoWork() const {
    auto work=std::make_shared<PlaybackWork>(*this,root_);
    return work->Start()?work:nullptr;
}

void SweepSceneWork(const std::wstring& root) {
    File parent,folder;
    const auto dir=root+L"\\scene-work";
    if (!parent.pin(root) || !folder.pin(dir)) return;
    WIN32_FIND_DATAW fd{};
    HANDLE h=FindFirstFileW((dir+L"\\*.lock").c_str(),&fd);
    if (h==INVALID_HANDLE_VALUE) return;
    do {
        std::wstring_view name=fd.cFileName;
        if (name.size()!=43 || name.front()!=L'{' || name.substr(37)!=L"}.lock" ||
            name.substr(1,36).find_first_not_of(L"0123456789abcdefABCDEF-")!=name.npos) continue;
        auto base=dir+L"\\"+std::wstring(name.substr(0,38));
        File guard;
        guard.h=CreateFileW((base+L".lock").c_str(),DELETE|FILE_READ_ATTRIBUTES,0,nullptr,OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
        U64 size=0;
        if (!guard.regular(&size) || size) continue;
        bool clean=true;
        for (auto suffix:{L".py",L".cam",L".glb"}) {
            File file;
            file.h=CreateFileW((base+suffix).c_str(),DELETE|FILE_READ_ATTRIBUTES,0,nullptr,
                               OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
            if (file.ok()?(!file.regular() || !file.drop()):!Missing()) clean=false;
        }
        if (clean) guard.drop();
    } while (FindNextFileW(h,&fd));
    FindClose(h);
}

} // namespace glimpse::storage
