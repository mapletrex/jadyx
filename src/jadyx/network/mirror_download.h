// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Downloads one file from several servers that hold the same copy. GameBanana sends each download to
// one of about twenty file servers, and at any moment some of them give 100 KB/s while others give
// 10 MB/s. So a few connections each fetch pieces of the file, the first ones from different
// servers. One that turns out slow goes on with its piece at a better server, and one with nothing
// left to do takes over part of the piece that would end last.
//
// Pieces are given to the caller in order, so what is on disk is always a plain beginning of the
// file: it resumes, and is hashed as it grows, like a download over one connection. Only standard
// C++ here (the requests go through RangeTransport): tools/xbox/tests/mirror-download.cpp runs it
// against local servers.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <vector>

namespace Jadyx::Http {

/// The body of an answer to a range request.
class RangeStream {
public:
    virtual ~RangeStream() = default;
    /// Reads at most `size` bytes as soon as some arrive: how many, 0 at the end, -1 when the
    /// connection dropped, stalled or was stopped.
    virtual std::int64_t Read(char* out, std::size_t size, std::stop_token stop) = 0;
};

struct RangeAnswer {
    int status{};                        ///< HTTP status; 0 without an answer.
    std::uint64_t first{};               ///< From Content-Range, with a 206.
    std::uint64_t total{};               ///< The whole file's size, from Content-Range.
    std::unique_ptr<RangeStream> stream; ///< With a 206.
};

/// One of the parallel connections, used from one thread, an answer at a time. Asking the same
/// server again after a body read to its end should reuse what is open: a new connection costs
/// several round trips and starts slowly.
class RangeConnection {
public:
    virtual ~RangeConnection() = default;
    /// GET with "Range: bytes=first-last". `stop` ends this request alone too, when another
    /// connection took over what it was for; it has to be noticed within a moment.
    virtual RangeAnswer Open(const std::string& url, std::uint64_t first, std::uint64_t last,
                             std::stop_token stop) = 0;
};

class RangeTransport {
public:
    virtual ~RangeTransport() = default;
    /// Called from several threads at once.
    virtual std::unique_ptr<RangeConnection> Connect() = 0;
    /// Around everything a connection's thread does (its COM apartment).
    virtual void EnterThread() {}
    virtual void LeaveThread() {}
};

struct MirrorOptions {
    unsigned connections = 4;             ///< At once, over all servers.
    std::size_t first_piece = 1u << 20;   ///< Bytes of a connection's first request.
    std::size_t largest_piece = 16u << 20; ///< Later ones are about three seconds' worth, up to this.
    std::size_t memory = 64u << 20;       ///< Pieces held at most, waiting for an earlier one.
    unsigned servers = 8;                 ///< Servers tried at most.
    double slow = 1u << 20;               ///< Bytes/s under which an untried server is worth a try.
};

enum class MirrorResult : std::uint8_t {
    Done,
    Network, ///< No server gave the rest. What was handed over stays good.
    Busy,    ///< The site asked for fewer requests (429 or 503): go on with one connection.
    Write,   ///< `sink` refused.
    Cancelled,
};

struct MirrorReport {
    unsigned tried{};       ///< Servers that were asked for something.
    unsigned failed{};      ///< Of those, how many were given up: no answer, dropped, not there.
    unsigned switched{};    ///< Times a slow or silent connection was replaced.
    std::string best;       ///< URL of the server that gave the best speed.
    std::uint64_t speed{};  ///< Its bytes/s over one connection.
};

/// Fetches bytes [from, total) of the file found at every one of `urls` (the server the site chose
/// first) and hands them to `sink` in order, never from two threads at once. `progress` gets the
/// bytes that arrived, `from` included.
MirrorResult DownloadFromMirrors(RangeTransport& transport, const std::vector<std::string>& urls,
                                 std::uint64_t from, std::uint64_t total,
                                 const std::function<bool(const char*, std::size_t)>& sink,
                                 std::stop_token stop,
                                 const std::function<void(std::uint64_t)>& progress,
                                 MirrorReport& report, const MirrorOptions& options = {});

} // namespace Jadyx::Http
