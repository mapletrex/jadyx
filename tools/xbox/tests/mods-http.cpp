// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// The mod store's downloads over the production WinRT transport: DownloadMirrored against local
// servers (mods-http.py), and the whole queue against GameBanana ("live"). Built and run by
// run-mod-download-gates.ps1; silences logging only for this standalone harness.
#include "common/logging.h"
#undef LOG_INFO
#undef LOG_WARNING
#define LOG_INFO(...) ((void)0)
#define LOG_WARNING(...) ((void)0)
#include "jadyx/mods/gamebanana.cpp"
#include "jadyx/mods/mod_downloads.cpp"
#include "jadyx/network/http.cpp"
#include "jadyx/network/mirror_download.cpp"

#include <cstdio>
#include <cstdlib>
#include <iostream>

namespace {
using namespace Jadyx;
using Seconds = std::chrono::duration<double>;

void Require(bool ok, const char* what) {
    if (ok) return;
    std::cout << "FAIL: " << what << std::endl;
    std::_Exit(1);
}

const char* Name(const std::optional<Http::DownloadError>& result) {
    if (!result) return "unavailable";
    switch (*result) {
    case Http::DownloadError::None: return "done";
    case Http::DownloadError::Network: return "network";
    case Http::DownloadError::Checksum: return "checksum";
    case Http::DownloadError::TooLarge: return "toolarge";
    case Http::DownloadError::Write: return "write";
    case Http::DownloadError::Cancelled: return "cancelled";
    }
    return "?";
}

/// mods-http local <part> <md5> <size> <expected> <stop after ms, 0 never> <url> <mirror>...
int Local(int argc, char** argv) {
    const std::filesystem::path part = argv[2];
    const std::string md5 = argv[3], expected = argv[5], url = argv[7];
    const auto size = std::stoull(argv[4]);
    std::stop_source stop;
    std::jthread later;
    if (const int ms = std::atoi(argv[6]))
        later = std::jthread{[&stop, ms] {
            std::this_thread::sleep_for(std::chrono::milliseconds{ms});
            stop.request_stop();
        }};
    std::string detail, sent;
    std::uint64_t last = 0;
    Http::MirrorReport report;
    const auto start = std::chrono::steady_clock::now();
    const auto result = Http::DownloadMirrored(
        url, part, md5, size,
        [&](const std::string& sent_to) {
            sent = sent_to;
            std::vector<std::string> urls{sent_to};
            for (int i = 8; i < argc; ++i)
                if (sent_to != argv[i]) urls.push_back(argv[i]);
            return urls;
        },
        stop.get_token(),
        [&](std::uint64_t done, std::uint64_t total) {
            Require(done >= last && done <= total && total == size, "progress only grows");
            last = done;
        },
        detail, report);
    const double seconds = Seconds(std::chrono::steady_clock::now() - start).count();
    std::cout << Name(result) << " in " << seconds << " s, sent to " << sent << ", servers " << report.tried << ", failed "
              << report.failed << ", moved "
              << report.switched << ", best " << report.best << " at " << report.speed / 1024 << " KB/s " << detail << std::endl;
    Require(expected == Name(result), expected.c_str());
    return 0;
}

/// mods-http live <folder> <GameBanana game id>: a real mod of 12 to 60 MB, over one connection for
/// a few seconds and then through the queue as the app does it.
int Live(char** argv) {
    namespace GB = Mods::GameBanana;
    const std::filesystem::path folder = argv[2];
    std::filesystem::create_directories(folder);
    const auto list = Http::Get(GB::ModListUrl(std::atoll(argv[3]), GB::Sort::Popular, 1, {}), {});
    Require(list.has_value(), "GameBanana answers");
    const auto mods = GB::ParseModList(*list);
    Require(mods && !mods->mods.empty(), "the list has mods");
    Mods::DownloadRequest request;
    for (const auto& mod : mods->mods) {
        const auto page = Http::Get(GB::ModFilesUrl(mod.id), {});
        const auto detail = page ? GB::ParseModDetail(*page) : std::nullopt;
        if (!detail) continue;
        for (const auto& file : detail->files) {
            if (!file.safe || file.md5.empty() || file.size < (12u << 20) || file.size > (60u << 20)) continue;
            if (!request.url.empty() && file.size >= request.size) continue;
            request.key = "gb-" + std::to_string(file.id);
            request.url = file.url;
            request.md5 = file.md5;
            request.size = file.size;
            request.source.kind = Mods::SourceKind::GameBanana;
            request.source.archive = file.name;
        }
        if (!request.url.empty()) break;
    }
    Require(!request.url.empty(), "a file of the right size");
    std::cout << request.key << ": " << request.size / 1048576.0 << " MB" << std::endl;

    const auto servers = GB::ParseFileServers(Http::Get(GB::FileServersUrl(), {}).value_or(""));
    std::cout << servers.size() << " file servers are up" << std::endl;
    Require(servers.size() > 1, "the list of servers");

    {
        std::stop_source stop;
        std::jthread later{[&stop] {
            std::this_thread::sleep_for(std::chrono::seconds{8});
            stop.request_stop();
        }};
        std::uint64_t got = 0;
        std::string detail;
        const auto start = std::chrono::steady_clock::now();
        Http::Download(request.url, folder / "single.part", request.md5, 1ull << 30, stop.get_token(),
                       [&](std::uint64_t done, std::uint64_t) { got = done; }, detail);
        const double seconds = Seconds(std::chrono::steady_clock::now() - start).count();
        std::cout << "one connection: " << got / 1024.0 / seconds << " KB/s" << std::endl;
    }
    {
        Http::MirrorReport report;
        std::string detail, sent;
        const auto start = std::chrono::steady_clock::now();
        const auto result = Http::DownloadMirrored(
            request.url, folder / "mirrored.part", request.md5, request.size,
            [&](const std::string& sent_to) {
                sent = sent_to.substr(0, sent_to.find('/', 8));
                return GB::FileMirrors(sent_to, servers);
            },
            {}, {}, detail, report);
        const double seconds = Seconds(std::chrono::steady_clock::now() - start).count();
        std::cout << "several servers: " << Name(result) << ", " << request.size / 1024.0 / seconds << " KB/s; sent to "
                  << sent << ", tried " << report.tried << ", failed " << report.failed << ", moved " << report.switched << ", best "
                  << report.best.substr(0, report.best.find('/', 8)) << " " << detail << std::endl;
        Require(result == Http::DownloadError::None, "the file, checked against the site's MD5");
    }
    Mods::ModDownloads downloads{folder / "downloads"};
    downloads.Enqueue(request);
    const auto start = std::chrono::steady_clock::now();
    std::optional<Mods::FinishedDownload> finished;
    while (!(finished = downloads.TakeFinished())) {
        Require(std::chrono::steady_clock::now() - start < std::chrono::minutes{5}, "the queue ends");
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    std::cout << "the app's queue: " << request.size / 1024.0 / Seconds(std::chrono::steady_clock::now() - start).count()
              << " KB/s" << std::endl;
    Require(finished->error == Mods::ModError::None && std::filesystem::file_size(finished->file) == request.size,
            "the queue delivers the file");
    return 0;
}
} // namespace

int main(int argc, char** argv) {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    if (argc >= 9 && std::string_view{argv[1]} == "local") return Local(argc, argv);
    if (argc == 4 && std::string_view{argv[1]} == "live") return Live(argv);
    std::cout << "local <part> <md5> <size> <expected> <stop ms> <url> <mirror>... | live <folder> <game>" << std::endl;
    return 2;
}
