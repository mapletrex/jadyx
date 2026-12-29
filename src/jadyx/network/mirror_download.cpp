// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/network/mirror_download.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>

namespace Jadyx::Http {
namespace {
using Clock = std::chrono::steady_clock;

/// A server fails this often (no answer, a dropped connection) before it is left alone.
constexpr unsigned MaxFailures = 2;
/// Another server must be this much faster before a connection leaves its own.
constexpr double WorthMoving = 3.0;
constexpr std::size_t ReadSize = 256u << 10;

struct Server {
    std::string url;
    double speed{};     ///< Bytes/s of one connection, the last measured; 0 when unknown.
    unsigned active{};  ///< Connections on it now.
    unsigned failures{};
    bool tried{};
    bool bad{};
};

struct Piece {
    std::uint64_t first{};
    std::vector<char> data;
    std::size_t filled{};
    bool ready{};
};

class Job {
public:
    Job(RangeTransport& transport_, const std::vector<std::string>& urls, std::uint64_t from,
        std::uint64_t total_, const std::function<bool(const char*, std::size_t)>& sink_,
        const std::function<void(std::uint64_t)>& progress_, const MirrorOptions& options_)
        : transport{transport_}, total{total_}, sink{sink_}, progress{progress_}, options{options_},
          next{from}, arrived{from} {
        for (const auto& url : urls) servers.push_back({url});
    }

    MirrorResult Run(std::stop_token outside, MirrorReport& report) {
        const std::stop_callback forward{outside, [this] { stop.request_stop(); }};
        // The condition variable below has no stop token of its own (plain mutex): wake it.
        const std::stop_callback wake_all{stop.get_token(), [this] {
                                              const std::scoped_lock lock{mutex};
                                              wake.notify_all();
                                          }};
        const auto pieces = (total - next + options.piece - 1) / options.piece;
        const auto count = std::clamp<std::uint64_t>(pieces, 1, std::max(options.connections, 1u));
        {
            std::vector<std::jthread> threads;
            try {
                for (std::uint64_t i = 0; i < count; ++i) threads.emplace_back([this] { Work(); });
            } catch (const std::system_error&) {
                // Fewer connections are fine, none is not.
                if (threads.empty()) return MirrorResult::Network;
            }
        }
        const std::scoped_lock lock{mutex};
        report.switched = switched;
        for (const auto& server : servers) {
            report.tried += server.tried ? 1 : 0;
            if (!server.bad && server.speed > static_cast<double>(report.speed)) {
                report.speed = static_cast<std::uint64_t>(server.speed);
                report.best = server.url;
            }
        }
        if (failure) return *failure;
        if (outside.stop_requested()) return MirrorResult::Cancelled;
        return next == total && window.empty() ? MirrorResult::Done : MirrorResult::Network;
    }

private:
    void Fail(MirrorResult result) { // Without the lock.
        {
            const std::scoped_lock lock{mutex};
            if (!failure) failure = result;
        }
        stop.request_stop();
    }

    void Work() {
        try {
            transport.EnterThread();
        } catch (...) {
            Fail(MirrorResult::Network);
            return;
        }
        try {
            while (Piece* piece = Take()) {
                if (!Fetch(*piece) || !Deliver(*piece)) break;
            }
        } catch (...) {
            // Out of memory, or WinRT's own exception type: the download ends, the app does not.
            Fail(MirrorResult::Network);
        }
        transport.LeaveThread();
    }

    /// The next piece, once there is room for it; null when nothing is left to start.
    Piece* Take() {
        std::unique_lock lock{mutex};
        wake.wait(lock, [&] {
            return stop.stop_requested() || next == total || window.size() < std::max(options.window, 1u);
        });
        if (stop.stop_requested() || next == total) return nullptr;
        auto& piece = window.emplace_back(std::make_unique<Piece>());
        piece->first = next;
        piece->data.resize(static_cast<std::size_t>(std::min<std::uint64_t>(options.piece, total - next)));
        next += piece->data.size();
        return piece.get();
    }

    /// The best server for a connection that is free or leaves `leaving`; null when none is left.
    Server* Choose(const Server* leaving) {
        const std::scoped_lock lock{mutex};
        Server *untried = nullptr, *best = nullptr;
        double best_score = -1;
        unsigned tried = 0;
        for (auto& server : servers) {
            tried += server.tried ? 1 : 0;
            if (server.bad) continue;
            if (!server.tried) {
                if (!untried) untried = &server;
                continue;
            }
            // Shared between the connections on it; one never measured counts as the slowest.
            const double score = server.speed / (1.0 + 0.25 * server.active) - (&server == leaving ? 1 : 0);
            if (score > best_score || !best) {
                best_score = score;
                best = &server;
            }
        }
        const bool explore = untried && (!best || (tried < options.servers && best->speed < static_cast<double>(options.slow)));
        Server* chosen = explore ? untried : best;
        if (chosen) {
            chosen->tried = true;
            ++chosen->active;
        }
        return chosen;
    }

    /// Whether a connection at `speed` on `server` should move. Notes the speed.
    bool Judge(Server& server, double speed) {
        const std::scoped_lock lock{mutex};
        server.speed = speed;
        unsigned tried = 0;
        double other = 0;
        bool untried = false;
        for (const auto& candidate : servers) {
            tried += candidate.tried ? 1 : 0;
            if (candidate.bad || &candidate == &server) continue;
            if (!candidate.tried) untried = true;
            else other = std::max(other, candidate.speed / (1.0 + 0.25 * candidate.active));
        }
        const bool move = other > speed * WorthMoving ||
                          (untried && tried < options.servers && speed < static_cast<double>(options.slow) &&
                           other < static_cast<double>(options.slow));
        if (move) ++switched;
        return move;
    }

    void Leave(Server& server, bool failed, bool useless) {
        const std::scoped_lock lock{mutex};
        --server.active;
        if (failed && ++server.failures >= MaxFailures) server.bad = true;
        if (useless) server.bad = true;
    }

    /// Fills a piece, moving between servers as needed; false when the download is over.
    bool Fetch(Piece& piece) {
        const auto token = stop.get_token();
        const Server* leaving = nullptr;
        while (piece.filled < piece.data.size()) {
            if (token.stop_requested()) return false;
            Server* const server = Choose(leaving);
            if (!server) {
                Fail(MirrorResult::Network);
                return false;
            }
            leaving = server;
            const auto started = Clock::now();
            const auto before = piece.filled;
            auto answer = transport.Open(server->url, piece.first + piece.filled,
                                         piece.first + piece.data.size() - 1, token);
            if (token.stop_requested()) {
                Leave(*server, false, false);
                return false;
            }
            if (answer.status == 429 || answer.status == 503) {
                Leave(*server, false, true);
                Fail(MirrorResult::Busy);
                return false;
            }
            if (answer.status != 206 || !answer.stream || answer.total != total ||
                answer.first != piece.first + piece.filled) {
                // No answer may be a passing problem; any other means the file is not there.
                Leave(*server, answer.status == 0, answer.status != 0);
                continue;
            }
            bool failed = false;
            auto judged = started;
            while (piece.filled < piece.data.size()) {
                const auto count = answer.stream->Read(piece.data.data() + piece.filled,
                                                       std::min(ReadSize, piece.data.size() - piece.filled), token);
                if (count <= 0) {
                    failed = true;
                    break;
                }
                piece.filled += static_cast<std::size_t>(count);
                {
                    const std::scoped_lock lock{progress_mutex};
                    arrived += static_cast<std::uint64_t>(count);
                    if (progress) progress(arrived);
                }
                const auto now = Clock::now();
                const std::chrono::duration<double> since = now - started, last = now - judged;
                if (since.count() < options.judge_after || last.count() < 0.5) continue;
                judged = now;
                if (piece.filled < piece.data.size() &&
                    Judge(*server, static_cast<double>(piece.filled - before) / since.count()))
                    break;
            }
            answer.stream.reset();
            if (token.stop_requested()) {
                Leave(*server, false, false);
                return false;
            }
            if (piece.filled == piece.data.size()) {
                // The time to the answer counts: it is part of what every piece costs.
                const std::chrono::duration<double> took = Clock::now() - started;
                const std::scoped_lock lock{mutex};
                server->speed = static_cast<double>(piece.filled - before) / std::max(took.count(), 1e-3);
                server->failures = 0;
            }
            Leave(*server, failed, false);
        }
        return true;
    }

    /// Hands over the pieces that are next in the file; false when the download is over.
    bool Deliver(Piece& piece) {
        std::unique_lock lock{mutex};
        piece.ready = true;
        if (delivering) return !stop.stop_requested(); // The thread doing it takes this one as well.
        delivering = true;
        while (!window.empty() && window.front()->ready && !failure) {
            const auto front = std::move(window.front());
            window.pop_front();
            lock.unlock();
            const bool taken = sink(front->data.data(), front->data.size());
            if (!taken) Fail(MirrorResult::Write);
            lock.lock();
            wake.notify_all();
            if (!taken) break;
        }
        delivering = false;
        return !stop.stop_requested();
    }

    RangeTransport& transport;
    const std::uint64_t total;
    const std::function<bool(const char*, std::size_t)>& sink;
    const std::function<void(std::uint64_t)>& progress;
    const MirrorOptions options;

    std::stop_source stop;
    std::mutex mutex; ///< Guards all below but `arrived`.
    std::condition_variable wake;
    std::deque<Server> servers;
    std::deque<std::unique_ptr<Piece>> window; ///< In file order; the first is the next to hand over.
    std::uint64_t next{};                      ///< First byte no piece covers yet.
    std::optional<MirrorResult> failure;
    unsigned switched{};
    bool delivering{};

    std::mutex progress_mutex;
    std::uint64_t arrived{};
};

} // namespace

MirrorResult DownloadFromMirrors(RangeTransport& transport, const std::vector<std::string>& urls,
                                 std::uint64_t from, std::uint64_t total,
                                 const std::function<bool(const char*, std::size_t)>& sink,
                                 std::stop_token stop,
                                 const std::function<void(std::uint64_t)>& progress,
                                 MirrorReport& report, const MirrorOptions& options) {
    report = {};
    if (from >= total) return MirrorResult::Done;
    if (urls.empty() || options.piece == 0) return MirrorResult::Network;
    return Job{transport, urls, from, total, sink, progress, options}.Run(stop, report);
}

} // namespace Jadyx::Http
