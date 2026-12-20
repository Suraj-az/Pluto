// Compile with storage_cache.cpp. No resident, settings, real caches or registry.
#include "core/storage_cache.h"
#include <windows.h>
#include <winioctl.h>
#include <filesystem>
#include <fstream>
#include <cstdio>
#include <algorithm>
#include <vector>
#include <stdexcept>

namespace fs=std::filesystem;
using namespace glimpse::storage;
namespace {
int tests=0, notices=0;
bool Warn() { ++notices; return true; }
void Check(bool ok,const char* label) {
    printf("%s %s\n",ok?"PASS":"FAIL",label);
    if (!ok) throw std::runtime_error(label);
    ++tests;
}
void Write(const std::wstring& name,size_t n) {
    std::ofstream f(fs::path(name),std::ios::binary);
    if (!(f << std::string(n,'x'))) throw std::runtime_error("fixture write");
}
std::wstring Shader(const std::wstring& root,int i) {
    wchar_t file[48]{};
    swprintf_s(file,L"\\shader-cache\\%016x.cso",i);
    return root+file;
}
HANDLE Pin(const std::wstring& file,DWORD share=0) {
    HANDLE h=CreateFileW(file.c_str(),GENERIC_READ,share,nullptr,OPEN_EXISTING,0,nullptr);
    if (h==INVALID_HANDLE_VALUE) throw std::runtime_error("pin");
    return h;
}
HANDLE Child(const std::wstring& root,int i) {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr,path,MAX_PATH);
    auto args=L"\""+std::wstring(path)+L"\" \""+root+L"\" "+std::to_wstring(i);
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION proc{};
    if (!CreateProcessW(path,args.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&startup,&proc))
        throw std::runtime_error("child");
    CloseHandle(proc.hThread);
    return proc.hProcess;
}
bool Passed(HANDLE h) {
    DWORD code=1;
    if (WaitForSingleObject(h,15000)==WAIT_OBJECT_0) GetExitCodeProcess(h,&code);
    else TerminateProcess(h,1);
    CloseHandle(h);
    return code==0;
}
void Test(const std::wstring& root) {
    const char data[2048]{};
    CacheStore store(root,1000,Warn);
    auto a=Shader(root,1), b=Shader(root,2), c=Shader(root,3);
    Check(store.Shader(a,data,750) && store.Shader(b,data,199) && !notices,"94.9 percent silent");
    Check(store.Shader(c,data,1) && notices==1,"95 percent warning");
    Check(CacheStore(root,1000,Warn).Manage().Used()==950 && notices==1,"warning survives restart");
    Check(!store.Shader(a,data,8) && !store.Shader(root+L"\\shader-cache\\notes.txt",data,8),"never replace or escape");
    auto pin=Pin(a);
    Check(store.Shader(Shader(root,4),data,50) && fs::exists(a) && !fs::exists(b) && fs::exists(c)
          && store.Manage().Used()==801,"100 percent evicts oldest idle unit only");
    Check(store.Shader(Shader(root,5),data,149) && notices==2,"second warning after rearm");
    auto reduced=CacheStore(root,500).Manage(CacheAction::ApplyLimit);
    Check(reduced.blocked && reduced.skipped==1 && reduced.Used()==750 && !store.Shader(b,data,30),
          "lower cap blocks stale writer with pinned data");
    CloseHandle(pin);
    Check(store.Shader(b,data,150) && store.Manage().Used()==150 && store.Manage().limit==500,"new budget survives process boundary");
    Check(!store.Shader(c,data,501) && fs::exists(b),"oversize cannot evict");
    store.Manage(CacheAction::ApplyLimit);
    auto source=root+L"\\test.glb", target=root+L"\\blend-cache\\0000000000000abc.glb";
    Write(source,901);
    Check(!store.Scene(target,source) && fs::exists(source),"large render usable without displacing cache");
    Write(source,100);
    Write(root+L"\\test.cam",40);
    pin=Pin(source,FILE_SHARE_READ|FILE_SHARE_DELETE);
    Check(store.Scene(target,source) && store.Manage().models==290,"camera and GLB published under a single reservation");
    fs::create_directory(root+L"\\mpv-cache");
    auto video=root+L"\\mpv-cache\\shader_1234567890ABCDEF";
    Write(video,320);
    auto info=store.Manage(CacheAction::ClearModels);
    Check(info.video==320 && info.models==140 && info.skipped==1 && info.freed==150 && info.removed==1,
        "group clear counts bytes and respects an open scene");
    CloseHandle(pin);
    auto hard=Shader(root,9);
    Write(root+L"\\original.txt",45);
    fs::create_hard_link(root+L"\\original.txt",hard);
    std::vector<std::wstring> sentinels={L"\\blend-cache\\other.glb",L"\\shader-cache\\notes.txt",L"\\mpv-cache\\recording.wav",
        L"\\edits\\recovery",L"\\logs\\crash\\report.dmp",L"\\logs\\pluto.log",L"\\text-recovery\\draft",L"\\original.txt"};
    for (auto& f:sentinels) {
        fs::create_directories(fs::path(root+f).parent_path());
        if (!fs::exists(root+f)) Write(root+f,45);
    }
    info=store.Manage(CacheAction::ClearAll);
    Check(info.skipped==1 && info.freed==460 && info.removed==3 && info.models==45 && !info.video,
          "grouped clear preserves hard links");
    for (auto& f:sentinels) {
        std::ifstream in(fs::path(root+f),std::ios::binary);
        if (std::string(std::istreambuf_iterator<char>(in),{})!=std::string(45,'x')) throw std::runtime_error("protected file changed");
    }
    Check(true,"protected sentinels identical byte for byte");
    fs::remove(hard);
    {
        auto player=store.StartVideoWork();
        Check(bool(player),"private player workspace");
        const std::wstring key=L"\\shader_1234567890ABCDEF";
        Write(player->Path()+key,320);
        Write(player->Path()+L"\\shader_F1234567890ABCDE",1200);
        player->Collect();
        Check(store.Manage().video==320 && fs::exists(video),"playback obeys the shared limit");
        auto other=store.StartVideoWork();
        Check(other && fs::exists(other->Path()+key) && fs::exists(player->Path()+key),
              "warm shaders copied without sweeping another active engine");
        store.Manage(CacheAction::ClearVideo);
        player->Collect();
        other->Collect();
        Check(!store.Manage().video && !fs::exists(video),"clear stays cleared while a player is open");
        auto dir=player->Path();
        player.reset();
        Check(!fs::exists(dir),"unused working files released");
        auto stale=root+L"\\mpv-work-0111111111111111";
        fs::create_directory(stale);
        Write(stale+L"\\.pluto-player",0);
        Write(stale+key,25);
        Write(stale+L"\\outside.txt",15);
        auto newer=store.StartVideoWork();
        Check(newer && !fs::exists(stale+key) && fs::exists(stale+L"\\outside.txt"),
              "recover only generated shaders after worker exit");
    }
    auto work=root+L"\\scene-work";
    fs::create_directory(work);
    auto base=work+L"\\{a0000000-0000-0000-0000-000000000000}";
    Write(base+L".lock",0);
    Write(base+L".glb",77);
    pin=Pin(base+L".lock");
    SweepSceneWork(root);
    Check(fs::exists(base+L".glb"),"active conversion protected");
    CloseHandle(pin);
    SweepSceneWork(root);
    Check(!fs::exists(base+L".glb") && !fs::exists(base+L".lock"),"abandoned conversion swept");
    Check(Passed(Child(root,0)) && !store.Manage().unavailable,"abrupt child exit releases lease");
    pin=Pin(root+L"\\.cache-budget");
    Check(!store.Shader(a,data,100) && store.Manage().unavailable,"busy lease fails closed");
    CloseHandle(pin);
    auto start=GetTickCount64();
    HANDLE children[4]{};
    for (int i=0;i<4;++i) children[i]=Child(root,i+1);
    uint64_t peak=0;
    while (WaitForMultipleObjects(4,children,TRUE,2)==WAIT_TIMEOUT && GetTickCount64()-start<15000) {
        auto snapshot=store.Manage();
        if (!snapshot.unavailable) peak=std::max(snapshot.Used(),peak);
    }
    for (auto h:children) Check(Passed(h),"concurrent writer stayed below budget");
    info=store.Manage();
    peak=std::max(info.Used(),peak);
    printf("4 processes x 40 writes, peak sampled %llu / 1000 bytes, %llu ms\n",peak,GetTickCount64()-start);
    Check(peak<=1000 && info.Used()>0,"combined budget");
    store.Manage(CacheAction::ClearAll);
    for (int i=0;i<70;++i) Write(Shader(root,1000+i),1);
    info=store.Manage(CacheAction::ClearAll);
    Check(info.freed==70 && info.removed==70 && info.batches==3,"32 / 32 / 6 entries per cleanup batch");
    constexpr uint64_t cap=2ull<<30, threshold=cap-cap/20;
    CacheStore large(root,cap,Warn);
    large.Manage(CacheAction::ApplyLimit);
    notices=0;
    HANDLE sparse=CreateFileW(target.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,0,nullptr);
    DWORD n=0;
    LARGE_INTEGER end{};
    end.QuadPart=threshold-1;
    Check(DeviceIoControl(sparse,FSCTL_SET_SPARSE,nullptr,0,nullptr,0,&n,nullptr) &&
          SetFilePointerEx(sparse,end,nullptr,FILE_BEGIN) && SetEndOfFile(sparse),"sparse 2 GB fixture");
    CloseHandle(sparse);
    Check(large.Manage().Used()==threshold-1 && !notices && large.Shader(a,data,1) && notices==1,"2 GB threshold exactly 95 percent");
    Write(video,100);
    auto fill=root+L"\\blend-cache\\0000000000000aaa.glb";
    sparse=CreateFileW(fill.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,0,nullptr);
    end.QuadPart=cap-threshold-100;
    Check(DeviceIoControl(sparse,FSCTL_SET_SPARSE,nullptr,0,nullptr,0,&n,nullptr) &&
          SetFilePointerEx(sparse,end,nullptr,FILE_BEGIN) && SetEndOfFile(sparse),"sparse remainder");
    CloseHandle(sparse);
    info=large.Manage(CacheAction::ApplyLimit);
    Check(info.freed==threshold-1 && info.Used()==cap-threshold+1 && fs::exists(video),"2 GB trim keeps newer entries");
    auto link=root+L"\\link";
    fs::create_directory(link);
    std::error_code ec;
    fs::create_directory_symlink(root+L"\\mpv-cache",link+L"\\mpv-cache",ec);
    if (!ec) Check(CacheStore(link,1000).Manage(CacheAction::ClearAll).unavailable && fs::exists(video),"directory link refused");
    else printf("SKIP directory symlink privilege, exercise junction separately\n");
}
} // namespace

int wmain(int argc,wchar_t** argv) {
    try {
        if (argc==3) {
            int i=_wtoi(argv[2]);
            if (!i) {
                Pin(std::wstring(argv[1])+L"\\.cache-budget");
                ExitProcess(0);
            }
            CacheStore store(argv[1],100000);
            const char data[43]{};
            int writes=0;
            for (int k=0;k<40;++k) {
                writes+=store.Shader(Shader(argv[1],100*i+k),data,sizeof data);
                auto info=store.Manage();
                if (!info.unavailable && (info.Used()>1000 || info.limit!=1000)) return 2;
            }
            return writes?0:3;
        }
        auto root=fs::temp_directory_path()/(L"pluto-cache-check-"+std::to_wstring(GetCurrentProcessId())+L"-"+std::to_wstring(GetTickCount64()));
        if (!fs::create_directory(root)) return 1;
        Test(root.wstring());
        fs::remove_all(root);
        printf("PASS %d storage checks\n",tests);
        return 0;
    } catch (const std::exception& e) { printf("Error %s\n",e.what()); return 1; }
}
