// Direct handlers, with per-thread measurements compiled only for this target.
#define main storage_main
#include "../nfs_storage_test.cpp"
#undef main
#include "profile.h"
#include <atomic>

thread_local profile::Sample profile::sample;
using profile::sample;

static double percentile(std::vector<double> &values, size_t pct)
{
    CHECK(!values.empty());
    std::sort(values.begin(), values.end());
    return values[(values.size() * pct + 99) / 100 - 1];
}

static void metadata()
{
    constexpr unsigned count = 128;
    const auto fixed = root + "\\fixed";
    save(fixed, "DATA", 4);
    auto file = lookup("fixed");
    auto access = [&](const char *label, Bytes object, unsigned bits) {
        word(object, bits);
        sample = {};
        std::vector<double> times;
        unsigned grant = 0;
        for (unsigned i = 0; i < count; ++i) {
            profile::Timer timer;
            const auto response = request(4, object, 0);
            times.push_back(timer.lap());
            const auto mask = get(response, 92);
            CHECK(!(mask & ~bits) && (!i || mask == grant));
            grant = mask;
        }
        printf("ACCESS %s n=%u requested=%02x granted=%02x plan=%08lx combined=%u fallback=%u "
               "initial_error=%lu p50_us=%.2f p95_us=%.2f p99_us=%.2f\n", label, count,
               bits, grant, sample.mask, sample.combined, sample.fallback, sample.error,
               percentile(times, 50), percentile(times, 95), percentile(times, 99));
        CHECK(sample.combined == count);
    };
    access("file", file, 0x3d);
    access("directory", directory, 0x1f);
    {
        NfsFile held(CreateFileA(fixed.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
        CHECK(held.get() != INVALID_HANDLE_VALUE);
        access("shared", file, 0x3d);
    }
    // Measure a fixed, unrelated GETATTR alone and against a LOOKUP stream.
    for (unsigned clients : {1u, 2u}) {
        for (std::string mode : {"existing", "insert", "replace"}) {
            std::vector<std::string> names;
            for (unsigned i = 0; i < count; ++i) {
                names.push_back(mode + std::to_string(clients) + "-" + std::to_string(i));
                const auto path = root + "\\" + names.back();
                save(path, "old", 3);
                if (mode != "insert") lookup(names.back().c_str());
                if (mode == "replace") {
                    save(path + ".new", "current", 7);
                    CHECK(MoveFileExA((path + ".new").c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING));
                }
            }
            std::vector<double> attrs, times;
            std::atomic<bool> stop{false}, ready{false};
            auto reader = [&] {
                do {
                    profile::Timer timer;
                    auto reply = request(1, file, 0);
                    attrs.push_back(timer.lap());
                    CHECK(get64(reply, 24) == 4);
                    ready = true;
                } while (clients == 1 ? attrs.size() < count : !stop.load());
            };
            std::thread concurrent;
            if (clients == 1) reader();
            else {
                concurrent = std::thread(reader);
                while (!ready) std::this_thread::yield();
            }
            sample = {};
            for (const auto &name : names) {
                const auto arg = entry(name.c_str());
                profile::Timer timer;
                const auto response = request(3, arg, 0);
                times.push_back(timer.lap());
                CHECK(get64(response, 8 + NFS3_FHSIZE + 24) == (mode == "replace" ? 7 : 3));
            }
            stop = true;
            if (concurrent.joinable()) concurrent.join();
            printf("LOOKUP %s clients=%u n=%u conflicts=%u mean_us parent=%.2f name=%.2f child=%.2f "
                   "refresh=%.2f wait=%.2f hold=%.2f reopen=%.2f p95_us=%.2f GETATTR_n=%zu GETATTR_p95_us=%.2f\n",
                   mode.c_str(), clients, count, sample.conflicts, sample.parent/count, sample.name/count,
                   sample.child/count, sample.refresh/count, sample.wait/count, sample.hold/count,
                   sample.reopen/count, percentile(times, 95), attrs.size(), percentile(attrs, 95));
            CHECK(sample.conflicts == (mode == "replace" ? count : 0));
            for (const auto &name : names) CHECK(DeleteFileA((root + "\\" + name).c_str()));
        }
    }
    CHECK(DeleteFileA(fixed.c_str()));
}

int main(int argc, char **argv)
{
    if (argc != 2 || strcmp(argv[1], "metadata")) return 2;
    program.SetLogOn(false);
    char cwd[MAX_PATH];
    const DWORD length = GetCurrentDirectoryA(MAX_PATH, cwd);
    CHECK(length && length < MAX_PATH);
    const char *unc = getenv("WINNFSD_TEST_UNC_ROOT");
    if (unc) {
        CHECK(!strncmp(unc, "\\\\", 2) && strncmp(unc, "\\\\?\\", 4));
        root = std::string("\\\\?\\UNC\\") + (unc + 2);
    } else root = std::string("\\\\?\\") + cwd;
    root += "\\profile-" + std::to_string(GetCurrentProcessId());
    CHECK(CreateDirectoryA(root.c_str(), nullptr));
    RegisterNfsExportRoot(root.c_str());
    directory = handle(root);
    metadata();
    CHECK(RemoveDirectoryA(root.c_str()));
}
