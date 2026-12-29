// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The .zip a save travels in: stored entries, UTF-8 names, built and read in memory. Read only
// takes what Write makes, and checks every byte of it against its CRC: a copy of a save that was
// cut short or damaged on the disk is never put back.

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace Jadyx {

/// At most this many files and this many bytes in a save, both ways.
inline constexpr std::size_t SaveMaxFiles = 8192;
inline constexpr std::uint64_t SaveMaxImportBytes = 1ull << 30;
inline constexpr std::uint64_t SaveMaxExportBytes = 512ull << 20;

struct SaveZipEntry {
    std::string name;      ///< '/'-separated, ending in '/' for a folder.
    std::string_view data; ///< Inside the zip that was read.
};

class SaveZipWriter {
public:
    void Reserve(std::size_t bytes) { zip.reserve(bytes); }
    void Add(std::string_view name, std::string_view data);
    /// The finished archive; the writer is empty afterwards.
    std::string Finish();

private:
    std::string zip, central;
    std::uint32_t entries{};
};

/// The entries of an archive SaveZipWriter made; false when anything in it is not as written, or a
/// name would leave the folder it is written to.
bool ReadSaveZip(std::string_view zip, std::vector<SaveZipEntry>& entries);

/// Zips `folder`'s contents (stored, no compression) into `zip`. Returns an error word.
std::string ExportSaveFolder(const std::filesystem::path& folder, std::string& zip);

/// The last step of an import: the complete save in `staging`, beside `target`, takes its place, and
/// the one there is moved under `backups`. Returns an error word; `target` is unchanged on failure.
std::string PlaceSave(const std::filesystem::path& staging, std::uint64_t application,
                      const std::filesystem::path& target, const std::filesystem::path& backups,
                      const std::string& what, std::string* log);

} // namespace Jadyx
