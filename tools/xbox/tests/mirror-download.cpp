// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Build with src/jadyx/network/mirror_download.cpp. No network: servers are objects that sleep.
//   cl /std:c++20 /EHsc /Isrc tools\xbox\tests\mirror-download.cpp src\jadyx\network\mirror_download.cpp
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include "jadyx/network/mirror_download.h"

namespace {
using namespace Jadyx::Http;
using Clock = std::chrono::steady_clock;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        std::fflush(stdout);
        std::abort();
    }
}

struct Behaviour {
    double speed = 50e6;           ///< Bytes/s of one connection.
    int status = 206;
    std::size_t drop_after = 0;    ///< The connection ends after this much; 0 for never.
    std::uint64_t claimed_size = 0; ///< In Content-Range; 0 for the real one.
    bool hangs = false;            ///< Takes the request and never answers.
    std::size_t silent_after = 0;  ///< Sends nothing more after this much; 0 for never.
};

class Servers final : public RangeTransport {
public:
    explicit Servers(std::string file_) : file{std::move(file_)} {}
    std::map<std::string, Behaviour> behaviour;
    std::mutex mutex;
    std::map<std::string, std::size_t> sent;
    unsigned open{}, most{}, asked{};

    std::unique_ptr<RangeConnection> Connect() override { return std::make_unique<Line>(*this); }

    const std::string file;

private:
    /// Nothing comes until the request is ended, or for as long as a real one waits.
    static int Hang(std::stop_token stop) {
        const auto until = Clock::now() + std::chrono::seconds{20};
        while (!stop.stop_requested() && Clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds{20});
        return 0;
    }

    struct Line final : RangeConnection {
        explicit Line(Servers& servers_) : servers{servers_} {}
        RangeAnswer Open(const std::string& url, std::uint64_t first, std::uint64_t last, std::stop_token stop) override {
            const auto& server = servers.behaviour.at(url);
            if (server.hangs) return {Hang(stop), 0, 0, nullptr};
            if (server.status != 206) return {server.status, 0, 0, nullptr};
            {
                const std::scoped_lock lock{servers.mutex};
                servers.most = std::max(servers.most, ++servers.open);
                ++servers.asked;
            }
            return {206, first, server.claimed_size ? server.claimed_size : servers.file.size(),
                    std::make_unique<Body>(servers, url, server, first, last + 1)};
        }
        Servers& servers;
    };

    struct Body final : RangeStream {
        Body(Servers& servers_, std::string url_, Behaviour server_, std::uint64_t at_, std::uint64_t end_)
            : servers{servers_}, url{std::move(url_)}, server{server_}, at{at_}, end{end_} {}
        ~Body() override {
            const std::scoped_lock lock{servers.mutex};
            --servers.open;
        }
        std::int64_t Read(char* out, std::size_t size, std::stop_token stop) override {
            if (stop.stop_requested() || (server.drop_after && given >= server.drop_after)) return -1;
            if (server.silent_after && given >= server.silent_after) return Hang(stop) - 1;
            const auto step = std::max<std::size_t>(1, static_cast<std::size_t>(server.speed * 0.02));
            const auto count = static_cast<std::size_t>(std::min<std::uint64_t>({size, step, end - at}));
            // By the clock: many short sleeps add up to more on Windows.
            due += std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(static_cast<double>(count) / server.speed));
            std::this_thread::sleep_until(due);
            std::memcpy(out, servers.file.data() + at, count);
            at += count;
            given += count;
            const std::scoped_lock lock{servers.mutex};
            servers.sent[url] += count;
            return static_cast<std::int64_t>(count);
        }
        Servers& servers;
        const std::string url;
        const Behaviour server;
        std::uint64_t at, end;
        std::size_t given{};
        Clock::time_point due = Clock::now();
    };
};

struct Outcome {
    MirrorResult result{};
    std::string got;
    MirrorReport report;
    double seconds{};
};

Outcome Run(Servers& servers, std::uint64_t from = 0, std::stop_token stop = {}, std::size_t full_at = 0) {
    std::vector<std::string> urls;
    for (const auto& [url, unused] : servers.behaviour) urls.push_back(url);
    Outcome outcome;
    outcome.got = servers.file.substr(0, from);
    MirrorOptions options;
    options.first_piece = 1u << 20;
    options.slow = 4u << 20;
    std::uint64_t last = 0;
    const auto start = Clock::now();
    outcome.result = DownloadFromMirrors(
        servers, urls, from, servers.file.size(),
        [&](const char* data, std::size_t size) {
            if (full_at && outcome.got.size() >= full_at) return false;
            outcome.got.append(data, size);
            return true;
        },
        stop, [&](std::uint64_t arrived) {
            Check(arrived >= last && arrived <= servers.file.size(), "progress only grows");
            last = arrived;
        },
        outcome.report, options);
    outcome.seconds = std::chrono::duration<double>(Clock::now() - start).count();
    Check(servers.file.compare(0, outcome.got.size(), outcome.got) == 0, "the bytes are in order");
    Check(servers.open == 0 && servers.most <= options.connections, "connections are counted and closed");
    return outcome;
}

std::string File(std::size_t size) {
    std::string file(size, '\0');
    std::uint32_t x = 1;
    for (auto& c : file) c = static_cast<char>((x = x * 1664525 + 1013904223) >> 24);
    return file;
}
} // namespace

int main() {
    const auto file = File(24'000'003);
    {
        Servers servers{file}; // The site chose the slow one: alone it would take 160 s.
        servers.behaviour = {{"a", {150e3}}, {"b", {150e3}}, {"c", {20e6}}, {"d", {100e3}}};
        const auto outcome = Run(servers);
        Check(outcome.result == MirrorResult::Done && outcome.got == file, "slow server");
        Check(outcome.seconds < 8 && outcome.report.best == "c" && outcome.report.switched > 0, "it moved to the fast one");
        Check(servers.sent["c"] > file.size() * 8 / 10, "the fast one did the work");
    }
    {
        // Every server but the last one is slow and stays so: its part of the file must not hold up
        // the rest, and what the slow ones began is finished by the fast one.
        Servers servers{file};
        servers.behaviour = {{"a", {60e3}}, {"b", {80e3}}, {"c", {100e3}}, {"d", {8e6}}};
        const auto outcome = Run(servers);
        Check(outcome.result == MirrorResult::Done && outcome.got == file && outcome.seconds < 6, "nothing waits for a slow end");
    }
    {
        // Several good ones: large pieces, few requests, and all of them at work until the end.
        Servers servers{file};
        servers.behaviour = {{"a", {3e6}}, {"b", {3e6}}, {"c", {3e6}}, {"d", {3e6}}};
        const auto outcome = Run(servers);
        Check(outcome.result == MirrorResult::Done && outcome.got == file && outcome.seconds < 5, "faster than one connection, which takes 8 s");
        Check(servers.asked < 24, "without a request too many");
    }
    {
        Servers servers{file};
        servers.behaviour = {{"a", {20e6}}, {"b", {20e6}}};
        Check(Run(servers, 9'999'999).got == file, "resumes in the middle");
        Check(Run(servers, file.size()).result == MirrorResult::Done, "nothing left");
    }
    {
        Servers servers{file};
        servers.behaviour = {{"a", {20e6, 206, 300'000}}, {"b", {20e6, 404}}, {"c", {20e6, 206, 0, 7}}, {"d", {20e6, 200}}, {"e", {20e6}}};
        const auto outcome = Run(servers);
        Check(outcome.result == MirrorResult::Done && outcome.got == file, "one good server is enough");
        Check(!servers.sent.contains("c"), "another file's size is refused");
    }
    {
        // The one the site chose hangs, another stops halfway: neither holds up the rest for long.
        Servers servers{file};
        servers.behaviour = {{"a", {.hangs = true}}, {"b", {.speed = 4e6, .silent_after = 700'000}}, {"c", {4e6}}, {"d", {4e6}}};
        const auto outcome = Run(servers);
        Check(outcome.result == MirrorResult::Done && outcome.got == file && outcome.seconds < 9, "silent servers are left behind");
        servers.behaviour = {{"a", {.hangs = true}}, {"b", {20e6}}};
        const auto two = Run(servers);
        Check(two.result == MirrorResult::Done && two.got == file && two.seconds < 6, "one that answers is enough");
        const auto end = Run(servers, file.size() - 100'000);
        Check(end.result == MirrorResult::Done && end.got == file && end.seconds < 4, "also for the last bytes");
    }
    {
        Servers servers{file};
        servers.behaviour = {{"a", {20e6, 404}}, {"b", {20e6, 0}}};
        const auto none = Run(servers);
        Check(none.result == MirrorResult::Network && none.report.failed == 2, "no server has it");
        servers.behaviour = {{"a", {20e6}}, {"b", {20e6, 429}}};
        Check(Run(servers).result == MirrorResult::Busy, "asked for fewer requests");
    }
    {
        Servers servers{file};
        servers.behaviour = {{"a", {100e3}}, {"b", {100e3}}};
        std::stop_source stop;
        std::jthread later{[&] {
            std::this_thread::sleep_for(std::chrono::milliseconds{300});
            stop.request_stop();
        }};
        const auto outcome = Run(servers, 0, stop.get_token());
        Check(outcome.result == MirrorResult::Cancelled && outcome.seconds < 2, "stops at once");
        servers.behaviour = {{"a", {50e6}}};
        Check(Run(servers, 0, {}, 5'000'000).result == MirrorResult::Write, "a full disk");
    }
    std::puts("mirror-download: PASS");
}
