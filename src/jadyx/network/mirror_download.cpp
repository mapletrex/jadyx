// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/network/mirror_download.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <list>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <utility>

namespace Jadyx::Http {
namespace {
using Clock = std::chrono::steady_clock;
using Seconds = std::chrono::duration<double>;

/// A server fails this often (no answer, a dropped connection) before it is left alone.
constexpr unsigned MaxFailures = 2;
constexpr std::size_t ReadSize = 256u << 10;
/// Speeds are measured over this long; the first one of a connection, still speeding up, counts less.
constexpr double Sample = 0.3;
/// About what opening another connection costs.
constexpr double OpenCost = 0.6;
/// A connection takes over part of another's piece when that saves at least this many seconds.
constexpr double WorthSplitting = 0.5;

struct Server {
    std::string url;
    double speed{};     ///< Bytes/s of one connection, the last measured; 0 when unknown.
    unsigned active{};  ///< Connections on it now.
    unsigned failures{};
    bool tried{};
    bool bad{};
};

/// One of the parallel connections; used by its own thread and, with the lock, by the others.
struct Connection {
    Server* server{};
    double speed{}; ///< Bytes/s on that server, smoothed; 0 when unknown.
};

struct Piece {
    std::uint64_t first{};
    std::vector<char> data;
    std::size_t filled{};
    std::size_t limit{}; ///< Bytes it is made of: less than `data` once another took over its end.
    const Connection* owner{};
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
        const std::stop_callback wake_all{stop.get_token(), [this] {
                                              const std::scoped_lock lock{mutex};
                                              wake.notify_all();
                                          }};
        const auto count = std::clamp<std::uint64_t>((total - next + ReadSize - 1) / ReadSize, 1,
                                                     std::max(options.connections, 1u));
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
        return Finished() ? MirrorResult::Done : MirrorResult::Network;
    }

private:
    [[nodiscard]] bool Finished() const { return next == total && window.empty(); }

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
            Connection& connection = Connect();
            const auto line = transport.Connect();
            while (Piece* piece = Take(connection)) {
                if (!Fetch(connection, *line, *piece) || !Deliver(*piece)) break;
            }
        } catch (...) {
            // Out of memory, or WinRT's own exception type: the download ends, the app does not.
            Fail(MirrorResult::Network);
        }
        transport.LeaveThread();
    }

    /// They live as long as the job: a thread may look at another's while that one ends.
    Connection& Connect() {
        const std::scoped_lock lock{mutex};
        return connections.emplace_back();
    }

    // --- What to fetch -----------------------------------------------------------------------

    /// The next piece, or part of another connection's; null when nothing is left to fetch.
    Piece* Take(Connection& connection) {
        std::unique_lock lock{mutex};
        while (!stop.stop_requested()) {
            if (next < total) {
                // About three seconds' worth: a new request is cheap next to it, and a server that
                // slows down does not hold much.
                const auto wanted = connection.speed > 0 ? static_cast<std::size_t>(connection.speed * 3)
                                                         : options.first_piece;
                const auto least = std::min<std::size_t>(1u << 20, options.first_piece);
                const auto size = static_cast<std::size_t>(std::min<std::uint64_t>(
                    std::clamp(wanted, least, options.largest_piece), total - next));
                if (window.empty() || held + size <= options.memory) {
                    auto& piece = window.emplace_back();
                    piece.first = next;
                    piece.data.resize(size);
                    piece.limit = size;
                    piece.owner = &connection;
                    next += size;
                    held += size;
                    return &piece;
                }
            }
            if (Piece* const piece = Split(connection)) return piece;
            if (next == total && std::all_of(window.begin(), window.end(),
                                             [](const Piece& piece) { return piece.ready; }))
                return nullptr;
            // A connection still at work may slow down or drop: be there to help.
            wake.wait_for(lock, std::chrono::milliseconds{200});
        }
        return nullptr;
    }

    /// Takes the end of the piece that would be complete last, when that is worth another request.
    Piece* Split(const Connection& connection) {
        const Server* const best = Best(nullptr);
        auto slowest = window.end();
        double longest = 0;
        for (auto it = window.begin(); it != window.end(); ++it) {
            const auto left = static_cast<double>(it->limit - it->filled);
            if (it->ready || !it->owner || left < 2.0 * ReadSize) continue;
            const double seconds = left / std::max(it->owner->speed, 1024.0);
            if (seconds > longest && it->owner->speed > 0) {
                longest = seconds;
                slowest = it;
            }
        }
        if (slowest == window.end()) return nullptr;
        const double theirs = slowest->owner->speed;
        const double mine = best && best->speed > 0 ? Share(*best, best->active) : theirs;
        const auto left = static_cast<double>(slowest->limit - slowest->filled);
        if (OpenCost + left / (theirs + mine) + WorthSplitting > longest) return nullptr;
        // Both should end together. What the other is reading now stays its own.
        const auto keep = slowest->filled + std::max(ReadSize, static_cast<std::size_t>(left * theirs / (theirs + mine)));
        if (keep + ReadSize > slowest->limit) return nullptr;
        Piece piece;
        piece.first = slowest->first + keep;
        piece.limit = slowest->limit - keep;
        piece.data.resize(piece.limit);
        piece.owner = &connection;
        slowest->limit = keep;
        held += piece.data.size();
        return &*window.insert(std::next(slowest), std::move(piece));
    }

    // --- Where from --------------------------------------------------------------------------

    /// What one more connection may get from a server that has `others` already.
    static double Share(const Server& server, unsigned others) {
        return server.speed / (1.0 + 0.5 * others);
    }

    /// The best server measured, for a connection on `current` (null for none).
    Server* Best(const Server* current) {
        Server* best = nullptr;
        double most = 0;
        for (auto& server : servers) {
            if (server.bad || !server.tried || server.speed <= 0) continue;
            const double share = Share(server, server.active - (&server == current && server.active ? 1 : 0));
            if (share > most) {
                most = share;
                best = &server;
            }
        }
        return best;
    }

    /// One more to try, as long as what is known is slow; one at a time after the first few.
    Server* Untried(double known) {
        unsigned tried = 0;
        bool measuring = false;
        Server* found = nullptr;
        for (auto& server : servers) {
            tried += server.tried ? 1 : 0;
            measuring |= server.tried && !server.bad && server.active && server.speed <= 0;
            if (!server.tried && !found) found = &server;
        }
        if (!found) return nullptr;
        if (tried < options.connections) return found;
        return tried < options.servers && known < options.slow && !measuring ? found : nullptr;
    }

    /// The server for a connection's next request; null when none is left.
    Server* Choose(Connection& connection, Server* wanted) {
        const std::scoped_lock lock{mutex};
        Server* chosen = wanted && !wanted->bad ? wanted : nullptr;
        if (!chosen) {
            Server* const current = connection.server && !connection.server->bad ? connection.server : nullptr;
            Server* const best = Best(nullptr);
            const double known = best ? Share(*best, best->active) : 0;
            // Staying is free of surprises: another has to be clearly better.
            if (current && current->speed > 0 && Share(*current, current->active) * 1.3 >= known) chosen = current;
            else chosen = best;
            if (Server* const untried = Untried(best ? best->speed : 0); untried && (!current || !chosen)) chosen = untried;
        }
        if (!chosen) // Nothing measured yet, or only what failed once: the least used.
            for (auto& server : servers)
                if (!server.bad && (!chosen || server.active < chosen->active)) chosen = &server;
        if (!chosen) return nullptr;
        if (chosen != connection.server) connection.speed = 0;
        connection.server = chosen;
        chosen->tried = true;
        ++chosen->active;
        return chosen;
    }

    /// Where a connection should go on with its piece; null to stay. Holds the lock.
    Server* Better(const Connection& connection, const Piece& piece) {
        const auto left = static_cast<double>(piece.limit - piece.filled);
        const double stay = left / std::max(connection.speed, 1.0);
        if (Server* const best = Best(connection.server); best && best != connection.server) {
            const double share = Share(*best, best->active);
            if (share > connection.speed * 1.5 && OpenCost + left / share < stay * 0.8) return best;
            if (share >= options.slow) return nullptr;
        }
        if (connection.speed >= options.slow || stay < 3 * OpenCost) return nullptr;
        return Untried(connection.speed);
    }

    void Leave(Connection& connection, bool failed, bool useless) {
        const std::scoped_lock lock{mutex};
        auto& server = *connection.server;
        --server.active;
        if (failed && ++server.failures >= MaxFailures) useless = true;
        if (useless) server.bad = true;
        if (failed || useless) {
            connection.server = nullptr;
            connection.speed = 0;
        }
    }

    // --- Fetching ----------------------------------------------------------------------------

    /// Fills a piece, moving between servers as needed; false when the download is over.
    bool Fetch(Connection& connection, RangeConnection& line, Piece& piece) {
        const auto token = stop.get_token();
        Server* wanted = nullptr;
        while (!token.stop_requested()) {
            std::uint64_t first = 0, last = 0;
            {
                const std::scoped_lock lock{mutex};
                if (piece.filled >= piece.limit) return true;
                first = piece.first + piece.filled;
                last = piece.first + piece.limit - 1;
            }
            Server* const server = Choose(connection, std::exchange(wanted, nullptr));
            if (!server) {
                Fail(MirrorResult::Network);
                return false;
            }
            auto answer = line.Open(server->url, first, last, token);
            if (token.stop_requested()) {
                Leave(connection, false, false);
                return false;
            }
            if (answer.status == 429 || answer.status == 503) {
                Leave(connection, false, true);
                Fail(MirrorResult::Busy);
                return false;
            }
            if (answer.status != 206 || !answer.stream || answer.total != total || answer.first != first) {
                // No answer may be a passing problem; any other means the file is not there.
                Leave(connection, answer.status == 0, answer.status != 0);
                continue;
            }
            const bool failed = !Read(connection, piece, *answer.stream, wanted, token);
            answer.stream.reset();
            Leave(connection, failed, false);
        }
        return false;
    }

    /// Reads into a piece until it is full or another server is `wanted`; false when it dropped.
    bool Read(Connection& connection, Piece& piece, RangeStream& stream, Server*& wanted, std::stop_token token) {
        auto since = Clock::now();
        std::size_t bytes = 0;
        unsigned samples = 0;
        while (true) {
            std::size_t room = 0;
            {
                const std::scoped_lock lock{mutex};
                room = std::min(ReadSize, piece.limit - piece.filled);
            }
            if (room == 0) return true;
            const auto count = stream.Read(piece.data.data() + piece.filled, room, token);
            if (count <= 0) return token.stop_requested();
            {
                const std::scoped_lock lock{progress_mutex};
                arrived += static_cast<std::uint64_t>(count);
                if (progress) progress(arrived);
            }
            const std::scoped_lock lock{mutex};
            piece.filled += static_cast<std::size_t>(count);
            bytes += static_cast<std::size_t>(count);
            const double seconds = std::max(Seconds{Clock::now() - since}.count(), 0.001);
            const bool full = piece.filled == piece.limit;
            // The rest of a piece says little, unless the whole piece took no longer than that: a
            // server that fast is the one to find.
            if (seconds < (!full ? Sample : connection.speed > 0 ? Sample / 5 : 0)) continue;
            const double speed = static_cast<double>(bytes) / seconds;
            const bool rising = samples < 4 && speed > connection.speed * 1.25;
            connection.speed = connection.speed <= 0 || rising ? speed : connection.speed * 0.5 + speed * 0.5;
            connection.server->speed = connection.speed;
            connection.server->failures = 0;
            since = Clock::now();
            bytes = 0;
            ++samples;
            // A connection that is still speeding up is not judged yet.
            if (full || samples < 2 || (rising && samples < 4)) continue;
            wanted = Better(connection, piece);
            if (wanted) {
                ++switched;
                return true;
            }
        }
    }

    /// Hands over the pieces that are next in the file; false when the download is over.
    bool Deliver(Piece& piece) {
        std::unique_lock lock{mutex};
        piece.ready = true;
        piece.owner = nullptr;
        wake.notify_all();
        if (delivering) return !stop.stop_requested(); // The thread doing it takes this one as well.
        delivering = true;
        while (!window.empty() && window.front().ready && !failure) {
            const auto data = std::move(window.front().data);
            const auto size = window.front().limit;
            window.pop_front();
            lock.unlock();
            const bool taken = sink(data.data(), size);
            if (!taken) Fail(MirrorResult::Write);
            lock.lock();
            held -= data.size();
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
    std::mutex mutex; ///< Guards all below but `arrived`, and what connections and pieces hold.
    std::condition_variable wake;
    std::list<Server> servers;
    std::list<Connection> connections;
    std::list<Piece> window; ///< In file order; the first is the next to hand over.
    std::size_t held{};      ///< Bytes the window's pieces take in memory.
    std::uint64_t next{};    ///< First byte no piece covers yet.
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
    if (urls.empty() || options.first_piece == 0 || options.largest_piece < options.first_piece) return MirrorResult::Network;
    return Job{transport, urls, from, total, sink, progress, options}.Run(stop, report);
}

} // namespace Jadyx::Http
