// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/storage/solid_nsz.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <future>
#include <memory>
#include <string>
#include <string_view>

#include <zstd.h>

namespace Jadyx::SolidNsz {
namespace {
constexpr std::uint64_t HeaderSize = 0x4000; ///< Of an NCA, kept as it is at the start of an NCZ.
constexpr unsigned Exponent = 17;            ///< Of the new blocks: 128 KiB.
constexpr std::uint64_t BlockSize = 1ull << Exponent;
constexpr std::size_t Portion = 8u << 20;    ///< Read, and written, at a time.

std::uint32_t Get32(const std::uint8_t* bytes) {
    return std::uint32_t{bytes[0]} | std::uint32_t{bytes[1]} << 8 | std::uint32_t{bytes[2]} << 16 | std::uint32_t{bytes[3]} << 24;
}
std::uint64_t Get64(const std::uint8_t* bytes) {
    return Get32(bytes) | std::uint64_t{Get32(bytes + 4)} << 32;
}
void Put32(std::uint8_t* bytes, std::uint32_t value) {
    for (int i = 0; i < 4; ++i) bytes[i] = static_cast<std::uint8_t>(value >> (8 * i));
}
void Put64(std::uint8_t* bytes, std::uint64_t value) {
    Put32(bytes, static_cast<std::uint32_t>(value));
    Put32(bytes + 4, static_cast<std::uint32_t>(value >> 32));
}
bool Is(const std::uint8_t* bytes, std::string_view magic) {
    return std::memcmp(bytes, magic.data(), magic.size()) == 0;
}

/// Collects what is written and hands it over from another thread, so that unpacking goes on.
class Output {
public:
    Output(const Write& write_, const std::function<void(std::uint64_t)>& progress_)
        : write{write_}, progress{progress_} {
        filling.reserve(Portion);
        leaving.reserve(Portion);
    }
    ~Output() { if (busy.valid()) busy.wait(); }
    bool Add(const std::uint8_t* bytes, std::size_t count) {
        while (count) {
            const auto n = std::min(count, Portion - filling.size());
            filling.insert(filling.end(), bytes, bytes + n);
            bytes += n;
            count -= n;
            if (filling.size() == Portion && !Send()) return false;
        }
        return true;
    }
    bool Finish() { return Send() && Send(); }

private:
    bool Send() {
        if (busy.valid() && !busy.get()) return false;
        done += leaving.size();
        if (progress) progress(done);
        leaving.clear();
        std::swap(filling, leaving);
        if (!leaving.empty())
            busy = std::async(std::launch::async, [this] { return write(leaving.data(), leaving.size()); });
        return true;
    }
    const Write& write;
    const std::function<void(std::uint64_t)>& progress;
    std::vector<std::uint8_t> filling, leaving;
    std::future<bool> busy;
    std::uint64_t done{};
};

/// The table of a block NCZ whose blocks are all stored.
std::vector<std::uint8_t> Table(std::uint64_t body) {
    const auto count = (body + BlockSize - 1) / BlockSize;
    std::vector<std::uint8_t> table(static_cast<std::size_t>(24 + 4 * count));
    std::memcpy(table.data(), "NCZBLOCK", 8);
    table[8] = 2; // Version, type, unused, exponent.
    table[9] = 1;
    table[11] = static_cast<std::uint8_t>(Exponent);
    Put32(table.data() + 12, static_cast<std::uint32_t>(count));
    Put64(table.data() + 16, body);
    for (std::uint64_t i = 0; i < count; ++i)
        Put32(table.data() + 24 + 4 * i, static_cast<std::uint32_t>(std::min(BlockSize, body - i * BlockSize)));
    return table;
}
} // namespace

std::optional<Plan> Open(const ReadAt& read, std::uint64_t size) {
    std::uint8_t head[16];
    if (size < sizeof(head) || !read(0, head, sizeof(head)) || !Is(head, "PFS0")) return std::nullopt;
    const std::uint64_t count = Get32(head + 4), names = Get32(head + 8);
    if (!count || count > 4096 || names > (1u << 20)) return std::nullopt;
    const std::uint64_t header = 16 + 24 * count + names;
    Plan plan;
    plan.header.resize(static_cast<std::size_t>(header));
    if (header > size || !read(0, plan.header.data(), plan.header.size())) return std::nullopt;
    bool solid = false;
    std::uint64_t position = 0;
    for (std::uint64_t i = 0; i < count; ++i) {
        std::uint8_t* const entry = plan.header.data() + 16 + 24 * i;
        const std::uint64_t offset = Get64(entry), length = Get64(entry + 8), name = Get32(entry + 16);
        if (offset > size - header || length > size - header - offset || name >= names) return std::nullopt;
        Item item{header + offset, length, 0, 0};
        std::uint64_t made = length;
        std::string text;
        for (auto at = 16 + 24 * count + name; at < header && plan.header[at]; ++at)
            text += static_cast<char>(std::tolower(plan.header[at]));
        if (text.ends_with(".ncz") && length > HeaderSize + 24) {
            std::uint8_t magic[16];
            if (!read(item.at + HeaderSize, magic, sizeof(magic)) || !Is(magic, "NCZSECTN")) return std::nullopt;
            const std::uint64_t sections = Get64(magic + 8);
            // An update's patch data can take a section for every few KiB.
            if (!sections || sections > (1u << 20) || HeaderSize + 24 + sections * 64 > length) return std::nullopt;
            std::vector<std::uint8_t> table(static_cast<std::size_t>(sections * 64 + 8));
            if (!read(item.at + HeaderSize + 16, table.data(), table.size())) return std::nullopt;
            if (!Is(table.data() + sections * 64, "NCZBLOCK")) {
                std::uint64_t end = std::max(HeaderSize, Get64(table.data()));
                for (std::uint64_t j = 0; j < sections; ++j) {
                    const auto from = Get64(table.data() + j * 64), bytes = Get64(table.data() + j * 64 + 8);
                    if ((j && from != end) || bytes > (1ull << 40)) return std::nullopt;
                    end = from + bytes;
                    if (end > (1ull << 40)) return std::nullopt;
                }
                if (end <= HeaderSize) return std::nullopt;
                solid = true;
                item.data = HeaderSize + 16 + sections * 64;
                item.body = end - HeaderSize;
                made = item.data + 24 + 4 * ((item.body + BlockSize - 1) / BlockSize) + item.body;
            }
        }
        plan.items.push_back(item);
        Put64(entry, position);
        Put64(entry + 8, made);
        position += made;
    }
    if (!solid) return std::nullopt;
    plan.size = header + position;
    return plan;
}

Result Convert(const ReadAt& read, const Plan& plan, const Write& write,
               const std::function<void(std::uint64_t)>& progress, std::stop_token stop) {
    Output out{write, progress};
    std::vector<std::uint8_t> in(Portion), unpacked(1u << 20);
    if (!out.Add(plan.header.data(), plan.header.size())) return Result::Write;
    const std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> context{ZSTD_createDCtx(), &ZSTD_freeDCtx};
    if (!context) return Result::Damaged;
    ZSTD_DCtx_setParameter(context.get(), ZSTD_d_windowLogMax, ZSTD_dParam_getBounds(ZSTD_d_windowLogMax).upperBound);
    for (const auto& item : plan.items) {
        const std::uint64_t kept = item.body ? item.data : item.size;
        for (std::uint64_t at = 0; at < kept;) {
            if (stop.stop_requested()) return Result::Interrupted;
            const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(in.size(), kept - at));
            if (!read(item.at + at, in.data(), n)) return Result::Damaged;
            if (!out.Add(in.data(), n)) return Result::Write;
            at += n;
        }
        if (!item.body) continue;
        const auto table = Table(item.body);
        if (!out.Add(table.data(), table.size())) return Result::Write;
        ZSTD_DCtx_reset(context.get(), ZSTD_reset_session_only);
        std::uint64_t left = item.body;
        std::size_t state = 1;
        for (std::uint64_t at = item.data; at < item.size;) {
            const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(in.size(), item.size - at));
            if (!read(item.at + at, in.data(), n)) return Result::Damaged;
            at += n;
            ZSTD_inBuffer input{in.data(), n, 0};
            bool more = true;
            while (input.pos < input.size || more) {
                if (stop.stop_requested()) return Result::Interrupted;
                ZSTD_outBuffer output{unpacked.data(), unpacked.size(), 0};
                state = ZSTD_decompressStream(context.get(), &output, &input);
                if (ZSTD_isError(state) || output.pos > left) return Result::Damaged;
                left -= output.pos;
                if (!out.Add(unpacked.data(), output.pos)) return Result::Write;
                more = output.pos == output.size; // It may hold more than there was room for.
            }
        }
        if (left || state != 0) return Result::Damaged;
    }
    return out.Finish() ? Result::Done : Result::Write;
}

} // namespace Jadyx::SolidNsz
