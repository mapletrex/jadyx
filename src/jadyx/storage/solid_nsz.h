// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// A solid NSZ holds each NCA as one zstd stream, with no random access: a game cannot run from it.
// This rewrites one as a block NSZ (NCZBLOCK) with its blocks stored as they are. An NCZ's body is
// not encrypted in either kind, so no keys are involved.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <stop_token>
#include <vector>

namespace Jadyx::SolidNsz {

/// Fills `bytes` from `offset`; false when it cannot.
using ReadAt = std::function<bool(std::uint64_t offset, void* bytes, std::size_t count)>;
using Write = std::function<bool(const void* bytes, std::size_t count)>;

struct Item {
    std::uint64_t at{}, size{}; ///< In the solid file.
    std::uint64_t data{};       ///< Of an NCZ to unpack: where its stream starts, from `at`.
    std::uint64_t body{};       ///< Its unpacked bytes; 0 for what is copied.
};
struct Plan {
    std::vector<std::uint8_t> header; ///< The new file's PFS0 header.
    std::vector<Item> items;
    std::uint64_t size{}; ///< Of the new file.
};

/// How to rewrite the file; nullopt when it is not a (well-formed) solid NSZ.
std::optional<Plan> Open(const ReadAt& read, std::uint64_t size);

enum class Result { Done, Damaged, Write, Interrupted };
/// Writes the new file, in order. `progress` gets the bytes written.
Result Convert(const ReadAt& read, const Plan& plan, const Write& write,
               const std::function<void(std::uint64_t)>& progress, std::stop_token stop);

} // namespace Jadyx::SolidNsz
