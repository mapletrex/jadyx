// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/network/mirror_download.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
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
/// After this long without a byte, the rest of a piece goes to another connection; twice as long
/// for what was taken over already, or a slow line would only ever begin.
constexpr double Silence = 2.0;

struct Server {
    std::string url;
    double speed{};     ///< Bytes/s of one connection, the last measured; 0 when unknown.
    unsigned active{};  ///< Connections on it now.
    unsigned failures{}; ///< Since it last gave something.
    unsigned trouble{};  ///< Times it failed or went silent, ever.
    bool tried{};
    bool bad{};
};

/// One of the parallel connections; used by its own thread and, with the lock, by the others.
struct Connection {
    Server* server{};
    double speed{};           ///< Bytes/s on that server, smoothed; 0 when unknown.
    Clock::time_point heard;  ///< When it asked or got something last.
    std::stop_source request; ///< Ends the request it is waiting for.
};

/// Kept by the window and by the connection that fills it: one whose piece was completed for it may
/// still be writing to the part of `data` that no longer counts.
struct Piece {
    std::uint64_t first{};
    std::vector<char> data;
    std::size_t filled{};
    std::size_t limit{}; ///< Bytes it is made of: less than `data` once another took over its end.
    Connection* owner{}; ///< Null when it is ready.
    double silence = Silence;
    [[nodiscard]] bool Ready() const { return !owner; }
};
using PiecePtr = std::shared_ptr<Piece>;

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
                                              for (auto& connection : connections) connection.request.request_stop();
                                              wake.notify_all();
                                          }};
        // All of them for a small rest as well: one that has nothing to do opens nothing, and is there
        // when a server does not answer.
        const auto count = std::max(options.connections, 1u);
        {
            std::vector<std::jthread> threads;
            try {
                for (unsigned i = 0; i < count; ++i) threads.emplace_back([this] { Work(); });
            } catch (const std::system_error&) {
                // Fewer connections are fine, none is not.
                if (threads.empty()) return MirrorResult::Network;
            }
        }
        const std::scoped_lock lock{mutex};
        report.switched = switched;
        for (const auto& server : servers) {
            report.tried += server.tried ? 1 : 0;
            report.failed += server.bad ? 1 : 0;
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
            while (const auto piece = Take(connection)) {
                if (!Fetch(connection, *line, *piece) || !Deliver(connection, *piece)) break;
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
    PiecePtr Take(Connection& connection) {
        std::unique_lock lock{mutex};
        while (!stop.stop_requested()) {
            // What a silent server owes comes before anything new: all that follows waits for it.
            if (auto piece = TakeOver(connection)) return piece;
            if (next < total) {
                // About three seconds' worth: a new request is cheap next to it, and a server that
                // slows down does not hold much.
                const auto wanted = connection.speed > 0 ? static_cast<std::size_t>(connection.speed * 3)
                                                         : options.first_piece;
                const auto least = std::min<std::size_t>(1u << 20, options.first_piece);
                const auto size = static_cast<std::size_t>(std::min<std::uint64_t>(
                    std::clamp(wanted, least, options.largest_piece), total - next));
                if (window.empty() || held + size <= options.memory) {
                    auto piece = NewPiece(next, size, connection);
                    next += size;
                    window.push_back(piece);
                    return piece;
                }
            }
            if (auto piece = Split(connection)) return piece;
            if (next == total && std::all_of(window.begin(), window.end(),
                                             [](const PiecePtr& piece) { return piece->Ready(); }))
                return nullptr;
            // A connection still at work may slow down or drop: be there to help.
            wake.wait_for(lock, std::chrono::milliseconds{200});
        }
        return nullptr;
    }

    PiecePtr NewPiece(std::uint64_t first, std::size_t size, Connection& owner) {
        auto piece = std::make_shared<Piece>();
        piece->first = first;
        piece->data.resize(size);
        piece->limit = size;
        piece->owner = &owner;
        owner.heard = Clock::now(); // Its time starts here, however long it was idle.
        held += size;
        return piece;
    }

    /// The rest of the first piece whose server has gone silent, when there is another to ask.
    PiecePtr TakeOver(Connection& connection) {
        for (auto it = window.begin(); it != window.end(); ++it) {
            auto& piece = **it;
            if (piece.Ready() || piece.filled == piece.limit || !Silent(*piece.owner, piece.silence)) continue;
            Server* const silent = piece.owner->server;
            if (connection.speed <= 0 && std::none_of(servers.begin(), servers.end(), [&](const Server& server) {
                    return !server.bad && &server != silent && (!server.tried || server.speed > 0);
                }))
                continue;
            auto rest = NewPiece(piece.first + piece.filled, piece.limit - piece.filled, connection);
            rest->silence = piece.silence * 2;
            if (silent) silent->speed = 0; // Leaving it, the owner counts the failure.
            piece.owner->request.request_stop();
            piece.owner = nullptr;
            piece.limit = piece.filled;
            window.insert(std::next(it), rest);
            ++switched;
            return rest;
        }
        return nullptr;
    }

    static bool Silent(const Connection& connection, double seconds) {
        return Seconds{Clock::now() - connection.heard}.count() >= seconds;
    }

    /// Takes the end of the piece that would be complete last, when that is worth another request.
    PiecePtr Split(Connection& connection) {
        const Server* const best = Best(nullptr);
        auto slowest = window.end();
        double longest = 0;
        for (auto it = window.begin(); it != window.end(); ++it) {
            const auto& piece = **it;
            const auto left = static_cast<double>(piece.limit - piece.filled);
            if (piece.Ready() || piece.owner->speed <= 0 || left < 2.0 * ReadSize) continue;
            const double seconds = left / std::max(piece.owner->speed, 1024.0);
            if (seconds > longest) {
                longest = seconds;
                slowest = it;
            }
        }
        if (slowest == window.end()) return nullptr;
        auto& slow = **slowest;
        const double theirs = slow.owner->speed;
        const double mine = best && best->speed > 0 ? Share(*best, best->active) : theirs;
        const auto left = static_cast<double>(slow.limit - slow.filled);
        if (OpenCost + left / (theirs + mine) + WorthSplitting > longest) return nullptr;
        // Both should end together. What the other is reading now stays its own.
        const auto keep = slow.filled + std::max(ReadSize, static_cast<std::size_t>(left * theirs / (theirs + mine)));
        if (keep + ReadSize > slow.limit) return nullptr;
        auto piece = NewPiece(slow.first + keep, slow.limit - keep, connection);
        slow.limit = keep;
        window.insert(std::next(slowest), piece);
        return piece;
    }

    // --- Where from --------------------------------------------------------------------------

    /// Its speed, for less when it stops now and then.
    static double Worth(const Server& server) {
        return server.speed / (1.0 + 3.0 * server.trouble);
    }

    /// What one more connection may get from a server that has `others` already.
    static double Share(const Server& server, unsigned others) {
        return Worth(server) / (1.0 + 0.5 * others);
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
        Server* found = nullptr;
        for (auto& server : servers) {
            tried += server.tried ? 1 : 0;
            if (!server.tried && !found) found = &server;
        }
        if (!found) return nullptr;
        if (tried < options.connections) return found;
        const bool measuring = std::any_of(connections.begin(), connections.end(), [](const Connection& c) {
            return c.server && c.server->active && c.server->speed <= 0 && !Silent(c, Silence / 2);
        });
        return tried < options.servers && known < options.slow && !measuring ? found : nullptr;
    }

    /// The server for a connection's next request; null when none is left.
    Server* Choose(Connection& connection, const Piece& piece, Server* wanted) {
        const std::scoped_lock lock{mutex};
        Server* chosen = wanted && !wanted->bad ? wanted : nullptr;
        if (!chosen) {
            Server* const current = connection.server && !connection.server->bad ? connection.server : nullptr;
            Server* const best = Best(nullptr);
            const double known = best ? Share(*best, best->active) : 0;
            // Staying is free of surprises: another has to be clearly better.
            if (current && current->speed > 0 && Share(*current, current->active) * 1.3 >= known) chosen = current;
            else chosen = best;
            // What was taken over is late already: no experiments with it.
            if (!chosen || (!current && piece.silence <= Silence))
                if (Server* const untried = Untried(best ? Worth(*best) : 0)) chosen = untried;
        }
        if (!chosen) // Nothing measured yet, or only what failed once: the least used.
            for (auto& server : servers)
                if (!server.bad && (!chosen || server.active < chosen->active)) chosen = &server;
        if (!chosen) return nullptr;
        if (chosen != connection.server) connection.speed = 0;
        connection.server = chosen;
        chosen->tried = true;
        ++chosen->active;
        connection.heard = Clock::now();
        connection.request = std::stop_source{};
        if (stop.stop_requested()) connection.request.request_stop();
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
        if (stay < 3 * OpenCost) return nullptr;
        return Untried(std::min(connection.speed, Worth(*connection.server)));
    }

    void Leave(Connection& connection, bool failed, bool useless) {
        const std::scoped_lock lock{mutex};
        auto& server = *connection.server;
        --server.active;
        if (failed) {
            server.speed = 0;
            ++server.trouble;
        }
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
        Server* wanted = nullptr;
        while (!stop.stop_requested()) {
            std::uint64_t first = 0, last = 0;
            {
                const std::scoped_lock lock{mutex};
                if (piece.owner != &connection || piece.filled >= piece.limit) return true;
                first = piece.first + piece.filled;
                last = piece.first + piece.limit - 1;
            }
            Server* const server = Choose(connection, piece, std::exchange(wanted, nullptr));
            if (!server) {
                Fail(MirrorResult::Network);
                return false;
            }
            const auto token = connection.request.get_token();
            auto answer = line.Open(server->url, first, last, token);
            if (stop.stop_requested()) {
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
        {
            const std::scoped_lock lock{mutex};
            connection.heard = since;
        }
        while (true) {
            std::size_t at = 0, room = 0;
            {
                const std::scoped_lock lock{mutex};
                if (piece.owner != &connection) return !token.stop_requested(); // Another has it now.
                at = piece.filled;
                room = std::min(ReadSize, piece.limit - at);
            }
            if (room == 0) return true;
            const auto count = stream.Read(piece.data.data() + at, room, token);
            if (count <= 0) return stop.stop_requested();
            const auto now = Clock::now();
            {
                const std::scoped_lock lock{mutex};
                if (piece.owner != &connection) return !token.stop_requested();
                connection.heard = now;
                piece.filled += static_cast<std::size_t>(count);
                arrived += static_cast<std::uint64_t>(count);
            }
            if (progress) {
                const std::scoped_lock lock{progress_mutex};
                progress(arrived);
            }
            const std::scoped_lock lock{mutex};
            bytes += static_cast<std::size_t>(count);
            const double seconds = std::max(Seconds{now - since}.count(), 0.001);
            const bool full = piece.filled == piece.limit;
            // The rest of a piece says little, unless the whole piece took no longer than that: a
            // server that fast is the one to find.
            if (seconds < (!full ? Sample : connection.speed > 0 ? Sample / 5 : 0)) continue;
            const double speed = static_cast<double>(bytes) / seconds;
            const bool rising = samples < 4 && speed > connection.speed * 1.25;
            connection.speed = connection.speed <= 0 || rising ? speed : connection.speed * 0.5 + speed * 0.5;
            connection.server->speed = connection.speed;
            connection.server->failures = 0;
            since = now;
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
    bool Deliver(const Connection& connection, Piece& filled) {
        std::unique_lock lock{mutex};
        if (filled.owner == &connection) filled.owner = nullptr;
        wake.notify_all();
        if (delivering) return !stop.stop_requested(); // The thread doing it takes this one as well.
        delivering = true;
        while (!window.empty() && window.front()->Ready() && !failure) {
            const auto piece = std::move(window.front());
            window.pop_front();
            lock.unlock();
            const bool taken = piece->limit == 0 || sink(piece->data.data(), piece->limit);
            if (!taken) Fail(MirrorResult::Write);
            lock.lock();
            held -= piece->data.size();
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
    std::mutex mutex; ///< Guards what follows up to `progress_mutex`, and what connections and pieces hold.
    std::condition_variable wake;
    std::list<Server> servers;
    std::list<Connection> connections;
    std::list<PiecePtr> window; ///< In file order; the first is the next to hand over.
    std::size_t held{};      ///< Bytes the window's pieces take in memory.
    std::uint64_t next{};    ///< First byte no piece covers yet.
    std::optional<MirrorResult> failure;
    unsigned switched{};
    bool delivering{};

    std::mutex progress_mutex; ///< One `progress` at a time.
    std::atomic<std::uint64_t> arrived{};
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
