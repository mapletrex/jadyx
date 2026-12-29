// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// An NCZ has two readers: DecompressNCZ serves the body decrypted, for playing, and
// DecompressNCZForInstall the NCA it was made from, for hashing and copying. Build with
// src/core/crypto/ncz_decompressor.cpp, src/core/crypto/aes_util.cpp, src/core/file_sys/vfs/vfs.cpp,
// src/core/file_sys/vfs/vfs_vector.cpp, src/common/fs/path_util.cpp and OpenSSL, zstd, fmt. The
// contents are made up here.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include <openssl/evp.h>
#include <zstd.h>

#include "common/assert.h"
#include "common/logging.h"
#include "core/crypto/ncz_decompressor.h"
#include "core/file_sys/vfs/vfs.h"
#include "core/file_sys/vfs/vfs_vector.h"

// Of common.lib, only what the sources above call when something is wrong.
void AssertFailedAt(const char* where) {
    std::printf("ASSERT: %s\n", where);
    std::abort();
}
void UnreachableAt(const char* where) {
    AssertFailedAt(where);
    std::abort();
}
namespace Common::Log {
void FmtLogMessageImpl(Class, Level, const char*, unsigned int, const char*, fmt::string_view format, const fmt::format_args& args) {
    std::printf("log: %s\n", fmt::vformat(format, args).c_str());
}
} // namespace Common::Log

namespace {
using Bytes = std::vector<u8>;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        std::fflush(stdout);
        std::abort();
    }
}

struct Section {
    u64 offset, size, type;
    std::array<u8, 16> key, counter;
};

/// OpenSSL directly, as nsz does it: one CTR stream from the section's start.
void Ctr(const Section& s, u8* data) {
    std::array<u8, 16> iv = s.counter;
    for (int i = 0; i < 8; ++i) iv[15 - i] = static_cast<u8>((s.offset >> 4) >> (8 * i));
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    EVP_EncryptInit_ex(ctx, EVP_aes_128_ctr(), nullptr, s.key.data(), iv.data());
    int written = 0;
    EVP_EncryptUpdate(ctx, data, &written, data, static_cast<int>(s.size));
    Check(written == static_cast<int>(s.size), "reference encryption");
    EVP_CIPHER_CTX_free(ctx);
}

void Put(Bytes& out, u64 value, int bytes) {
    for (int i = 0; i < bytes; ++i) out.push_back(static_cast<u8>(value >> (8 * i)));
}

struct Case {
    Bytes nca, ncz, plain;
};

Case Make(std::mt19937_64& random, u64 first, const std::vector<u64>& sizes, unsigned exponent, bool block) {
    std::vector<Section> sections;
    u64 at = first;
    for (std::size_t i = 0; i < sizes.size(); ++i) {
        Section s{at, sizes[i], std::array<u64, 4>{3, 4, 1, 3}[i % 4], {}, {}};
        for (auto& b : s.key) b = static_cast<u8>(random());
        for (int k = 0; k < 8; ++k) s.counter[k] = static_cast<u8>(random());
        sections.push_back(s);
        at += s.size;
    }
    Case c;
    c.plain.resize(at);
    for (std::size_t i = 0; i < at; ++i) c.plain[i] = (i / 5000) % 3 ? static_cast<u8>(i / 77) : static_cast<u8>(random());
    c.nca = c.plain;
    for (const auto& s : sections) if (s.type != 1) Ctr(s, c.nca.data() + s.offset);
    std::copy_n(c.nca.begin(), 0x4000, c.plain.begin()); // The first 0x4000 bytes are kept as they are.
    c.ncz.assign(c.nca.begin(), c.nca.begin() + 0x4000);
    // What lies between them and the first section is not encrypted.
    for (const char ch : std::string{"NCZSECTN"}) c.ncz.push_back(static_cast<u8>(ch));
    Put(c.ncz, sections.size(), 8);
    for (const auto& s : sections) {
        Put(c.ncz, s.offset, 8); Put(c.ncz, s.size, 8); Put(c.ncz, s.type, 8); Put(c.ncz, 0, 8);
        c.ncz.insert(c.ncz.end(), s.key.begin(), s.key.end());
        c.ncz.insert(c.ncz.end(), s.counter.begin(), s.counter.end());
    }
    const Bytes body(c.plain.begin() + 0x4000, c.plain.end());
    const auto pack = [](const u8* data, std::size_t size) {
        Bytes out(ZSTD_compressBound(size));
        out.resize(ZSTD_compress(out.data(), out.size(), data, size, 3));
        return out;
    };
    if (!block) {
        const auto packed = pack(body.data(), body.size());
        c.ncz.insert(c.ncz.end(), packed.begin(), packed.end());
        return c;
    }
    for (const char ch : std::string{"NCZBLOCK"}) c.ncz.push_back(static_cast<u8>(ch));
    const std::size_t step = std::size_t{1} << exponent, count = (body.size() + step - 1) / step;
    c.ncz.insert(c.ncz.end(), {2, 1, 0, static_cast<u8>(exponent)});
    Put(c.ncz, count, 4);
    Put(c.ncz, body.size(), 8);
    Bytes blocks;
    for (std::size_t i = 0; i < count; ++i) {
        const auto size = std::min(step, body.size() - i * step);
        auto packed = pack(body.data() + i * step, size);
        if (packed.size() >= size || i % 3 == 2) packed.assign(body.data() + i * step, body.data() + i * step + size);
        Put(c.ncz, packed.size(), 4);
        blocks.insert(blocks.end(), packed.begin(), packed.end());
    }
    c.ncz.insert(c.ncz.end(), blocks.begin(), blocks.end());
    return c;
}

void Same(const FileSys::VirtualFile& file, const Bytes& want, std::mt19937_64& random, const char* what) {
    Check(file && file->GetSize() == want.size(), what);
    Check(file->ReadBytes(want.size()) == want, what);
    Bytes buffer(400'000);
    for (int i = 0; i < 3000; ++i) {
        const std::size_t at = random() % want.size(), size = 1 + random() % (i % 2 ? 40 : buffer.size() - 1);
        const auto got = file->Read(buffer.data(), size, at);
        Check(got == std::min(size, want.size() - at) && std::equal(buffer.begin(), buffer.begin() + got, want.begin() + at), what);
    }
    Check(file->Read(buffer.data(), 10, want.size()) == 0, "nothing past the end");
}
} // namespace

int main() {
    std::mt19937_64 random{7};
    const std::vector<std::vector<u64>> shapes{
        {300'000}, {70'000, 0x10010, 130'000, 16, 48, 99'999}, std::vector<u64>(300, 0x410), {0x4000, 200'003}};
    for (const u64 first : {0x4000ull, 0xC00ull, 0x8000ull}) {
        for (const auto& shape : shapes) {
            // A CTR section starts on a 16-byte boundary, like every one nsz writes.
            const auto c = Make(random, first, shape, 14 + random() % 5, true);
            const auto ncz = std::make_shared<FileSys::VectorVfsFile>(c.ncz, "00.ncz");
            Check(Core::Crypto::IsBlockCompressedNCZ(ncz), "it is a block NCZ");
            const auto play = Core::Crypto::DecompressNCZ(ncz, "00.nca");
            Check(play && play->HasDecryptedSections(), "playing reads it decrypted");
            Same(play, c.plain, random, "the decrypted body");
            const auto install = Core::Crypto::DecompressNCZForInstall(ncz, "00.nca");
            Check(install && !install->HasDecryptedSections() && install->GetName() == "00.nca", "installing does not");
            Same(install, c.nca, random, "the original NCA");
        }
    }
    const auto solid = Make(random, 0x4000, {70'000, 0x10010, 50'000}, 0, false);
    const auto ncz = std::make_shared<FileSys::VectorVfsFile>(solid.ncz, "00.ncz");
    Check(!Core::Crypto::DecompressNCZ(ncz, "00.nca"), "a solid NCZ cannot be played");
    Same(Core::Crypto::DecompressNCZForInstall(ncz, "00.nca"), solid.nca, random, "a solid NCZ installs");
    std::puts("ncz-original: PASS");
}
