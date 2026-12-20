// Native test of the commit primitive with disposable fixtures and no editor window.
#include "edit/edit_save.h"
#include "edit/edit_shell.h"
#include <barrier>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace fs = std::filesystem;

namespace glimpse::edit {
// The console test links just edit_save.cpp. The shell versions are exercised by test-save.ps1.
std::wstring DirOf(const std::wstring& path) { return fs::path(path).parent_path().wstring(); }
std::wstring ExtOf(const std::wstring& path) {
    auto ext = fs::path(path).extension().wstring();
    return ext.empty() ? ext : ext.substr(1);
}
void Job::Progress(float, const std::wstring&) {}
} // namespace glimpse::edit

using namespace glimpse::edit;

static void Check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
    std::cout << "PASS " << what << '\n';
}
static void Write(const fs::path& path, const char* text) {
    std::ofstream out(path, std::ios::binary);
    if (!(out << text)) throw std::runtime_error("couldn't write test fixture");
}
static std::string Read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

int wmain(int argc, wchar_t** argv) {
    if (argc != 2 || !fs::create_directory(argv[1])) return 2;
    fs::path root = argv[1];
    try {
        const auto collision = (root / L"collision.txt").wstring();
        auto absent = ReadEditFileRevision(collision);
        Check(absent.Missing(), "Save As recorded a previously missing destination");
        EditSaveStage copy;
        Check(copy.Create(collision) == ERROR_SUCCESS, "created a private stage");
        Write(copy.File(), "edited");
        Write(collision, "newer");
        EditFileRevision published;
        Job copyJob;
        const auto collisionResult = copy.Publish(collision, absent, copyJob, published);
        Check((collisionResult == ERROR_ALREADY_EXISTS || collisionResult == ERROR_FILE_EXISTS) &&
              Read(collision) == "newer" && Read(copy.File()) == "edited" && !copy.Recovery().empty(),
              "late Save As collision kept both files");

        const auto cancelPath = (root / L"cancel.txt").wstring();
        EditSaveStage cancelled;
        Check(cancelled.Create(cancelPath) == ERROR_SUCCESS, "created a stage for cancellation");
        Write(cancelled.File(), "edited");
        Job cancelJob;
        cancelJob.Cancel();
        Check(cancelled.Publish(cancelPath, absent, cancelJob, published) == ERROR_CANCELLED &&
              !fs::exists(cancelPath) && cancelled.Recovery().empty(), "cancel before commit did not publish");
        fs::path partialStage;
        {
            EditSaveStage cleanup;
            const auto path = (root / L"cleanup.txt").wstring();
            Check(cleanup.Create(path) == ERROR_SUCCESS, "created a stage for cleanup");
            Write(cleanup.File(), "partial");
            partialStage = fs::path(cleanup.File()).parent_path();
        }
        Check(!fs::exists(partialStage) && !fs::exists(root / L"cleanup.txt"),
              "dropping a partial save removed its private stage");

        const auto original = (root / L"concurrent.txt").wstring();
        Write(original, "original");
        const auto expected = ReadEditFileRevision(original);
        Check(expected.Valid(), "captured the original identity and revision");
        EditSaveStage first, second;
        Check(first.Create(original) == ERROR_SUCCESS && second.Create(original) == ERROR_SUCCESS,
              "concurrent saves obtained distinct stages");
        Write(first.File(), "first");
        Write(second.File(), "second");
        Job a, b;
        EditFileRevision aPublished, bPublished;
        DWORD aResult = ERROR_GEN_FAILURE, bResult = ERROR_GEN_FAILURE;
        std::barrier start(2);
        std::thread t([&] {
            start.arrive_and_wait();
            aResult = first.Publish(original, expected, a, aPublished);
        });
        start.arrive_and_wait();
        bResult = second.Publish(original, expected, b, bPublished);
        t.join();
        Check((aResult == ERROR_SUCCESS && bResult == ERROR_REVISION_MISMATCH && Read(original) == "first") ||
              (bResult == ERROR_SUCCESS && aResult == ERROR_REVISION_MISMATCH && Read(original) == "second"),
              "only one commit won against the same revision");
        Job& winner = aResult == ERROR_SUCCESS ? a : b;
        winner.Cancel();
        Check(!winner.Cancelled(), "late cancel did not invalidate a committed save");
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL " << e.what() << '\n';
        return 1;
    }
}
