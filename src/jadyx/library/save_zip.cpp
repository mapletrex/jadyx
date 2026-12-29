// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/library/save_zip.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <system_error>
#include <utility>

#include "jadyx/mods/mod_layout.h"

namespace Jadyx {
namespace {

namespace fs = std::filesystem;

constexpr std::uint32_t LocalMagic = 0x04034B50, CentralMagic = 0x02014B50, EndMagic = 0x06054B50;
constexpr std::size_t LocalSize = 30, CentralSize = 46, EndSize = 22;

constexpr std::array<std::uint32_t, 256> CrcTable = [] {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t value = i;
        for (int bit = 0; bit < 8; ++bit) value = (value & 1) ? 0xEDB88320u ^ (value >> 1) : value >> 1;
        table[i] = value;
    }
    return table;
}();

std::uint32_t Crc32(std::string_view data) {
    std::uint32_t crc = 0xFFFFFFFFu;
    for (const unsigned char c : data) crc = CrcTable[(crc ^ c) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

void Put16(std::string& out, std::uint32_t value) {
    out += static_cast<char>(value & 0xFF);
    out += static_cast<char>((value >> 8) & 0xFF);
}

void Put32(std::string& out, std::uint32_t value) {
    Put16(out, value & 0xFFFF);
    Put16(out, value >> 16);
}

std::uint32_t Get16(std::string_view in, std::size_t at) {
    return static_cast<unsigned char>(in[at]) | (std::uint32_t{static_cast<unsigned char>(in[at + 1])} << 8);
}

std::uint32_t Get32(std::string_view in, std::size_t at) {
    return Get16(in, at) | (Get16(in, at + 2) << 16);
}

std::pair<std::uint16_t, std::uint16_t> DosNow() {
    const auto now = std::time(nullptr);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    const auto time = (local.tm_hour << 11) | (local.tm_min << 5) | (local.tm_sec / 2);
    const auto date = (std::max(local.tm_year - 80, 0) << 9) | ((local.tm_mon + 1) << 5) | local.tm_mday;
    return {static_cast<std::uint16_t>(time), static_cast<std::uint16_t>(date)};
}

std::string TitleName(std::uint64_t application) {
    char name[17];
    std::snprintf(name, sizeof(name), "%016llX", static_cast<unsigned long long>(application));
    return name;
}

std::string Utf8(const fs::path& path) {
    const auto text = path.generic_u8string();
    return {text.begin(), text.end()};
}

struct ZipEntry {
    std::string name; ///< '/'-separated, ending in '/' for a folder.
    fs::path path;
    std::uint64_t size{};
};

} // namespace

void SaveZipWriter::Add(std::string_view name, std::string_view data) {
    const auto [time, date] = DosNow();
    const auto crc = Crc32(data);
    const auto offset = static_cast<std::uint32_t>(zip.size());
    const auto size = static_cast<std::uint32_t>(data.size());
    // Local header: stored, UTF-8 names (bit 11).
    Put32(zip, LocalMagic);
    Put16(zip, 20);
    Put16(zip, 0x0800);
    Put16(zip, 0);
    Put16(zip, time);
    Put16(zip, date);
    Put32(zip, crc);
    Put32(zip, size);
    Put32(zip, size);
    Put16(zip, static_cast<std::uint32_t>(name.size()));
    Put16(zip, 0);
    zip += name;
    zip += data;
    Put32(central, CentralMagic);
    Put16(central, 20);
    Put16(central, 20);
    Put16(central, 0x0800);
    Put16(central, 0);
    Put16(central, time);
    Put16(central, date);
    Put32(central, crc);
    Put32(central, size);
    Put32(central, size);
    Put16(central, static_cast<std::uint32_t>(name.size()));
    Put16(central, 0);
    Put16(central, 0);
    Put16(central, 0);
    Put16(central, 0);
    Put32(central, name.ends_with('/') ? 0x10 : 0);
    Put32(central, offset);
    central += name;
    ++entries;
}

std::string SaveZipWriter::Finish() {
    const auto central_offset = static_cast<std::uint32_t>(zip.size());
    zip += central;
    Put32(zip, EndMagic);
    Put16(zip, 0);
    Put16(zip, 0);
    Put16(zip, entries);
    Put16(zip, entries);
    Put32(zip, static_cast<std::uint32_t>(central.size()));
    Put32(zip, central_offset);
    Put16(zip, 0);
    central.clear();
    entries = 0;
    return std::exchange(zip, {});
}

bool ReadSaveZip(std::string_view zip, std::vector<SaveZipEntry>& entries) {
    entries.clear();
    if (zip.size() < EndSize || Get32(zip, zip.size() - EndSize) != EndMagic) return false;
    const auto end = zip.size() - EndSize;
    const std::size_t count = Get16(zip, end + 10), central_size = Get32(zip, end + 12), central = Get32(zip, end + 16);
    if (central > end || central_size != end - central) return false;
    std::size_t at = central, expected = 0;
    for (std::size_t n = 0; n < count; ++n) {
        if (end - at < CentralSize || Get32(zip, at) != CentralMagic || Get16(zip, at + 10) != 0) return false;
        const std::size_t size = Get32(zip, at + 24), length = Get16(zip, at + 28), local = Get32(zip, at + 42);
        if (end - at - CentralSize < length || local != expected || central - local < LocalSize ||
            Get32(zip, local) != LocalMagic || central - local - LocalSize < length ||
            central - local - LocalSize - length < size)
            return false;
        const auto name = zip.substr(at + CentralSize, length);
        const auto data = zip.substr(local + LocalSize + length, size);
        const auto path = name.ends_with('/') ? name.substr(0, name.size() - 1) : name;
        if (!Mods::SafeRelativePath(std::string{path}) || zip.substr(local + LocalSize, length) != name ||
            Crc32(data) != Get32(zip, at + 16) || (name.ends_with('/') && size != 0))
            return false;
        entries.push_back({std::string{name}, data});
        at += CentralSize + length;
        expected = local + LocalSize + length + size;
    }
    return at == end && expected == central;
}

std::string ExportSaveFolder(const fs::path& folder, std::string& zip) {
    zip.clear();
    std::error_code ec;
    if (!fs::is_directory(folder, ec)) return "no_save";
    std::vector<ZipEntry> entries;
    std::uint64_t total = 0;
    bool any_file = false;
    for (fs::recursive_directory_iterator it{folder, ec}, end; it != end; it.increment(ec)) {
        if (ec) return "disk";
        if (it->is_symlink(ec)) {
            it.disable_recursion_pending();
            continue;
        }
        const auto relative = Utf8(it->path().lexically_relative(folder));
        if (it->is_directory(ec)) {
            entries.push_back({relative + "/", {}, 0});
        } else if (it->is_regular_file(ec)) {
            const auto size = it->file_size(ec);
            if (ec) return "disk";
            entries.push_back({relative, it->path(), size});
            total += size;
            any_file = true;
        } else {
            continue;
        }
        if (entries.size() > SaveMaxFiles || total > SaveMaxExportBytes) return "save_limit";
    }
    if (ec) return "disk";
    if (!any_file) return "no_save";
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return a.name < b.name; });

    SaveZipWriter writer;
    writer.Reserve(static_cast<std::size_t>(total) + entries.size() * 128);
    for (const auto& entry : entries) {
        std::string data;
        if (!entry.path.empty()) {
            std::ifstream file{entry.path, std::ios::binary};
            data.resize(static_cast<std::size_t>(entry.size));
            if (!file || !file.read(data.data(), static_cast<std::streamsize>(data.size()))) return "disk";
        }
        writer.Add(entry.name, data);
    }
    zip = writer.Finish();
    return {};
}

std::string PlaceSave(const fs::path& staging, std::uint64_t application, const fs::path& target,
                      const fs::path& backups, const std::string& what, std::string* log) {
    const auto fail = [&](const std::string& why) {
        if (log) *log = why;
        return std::string{"disk"};
    };
    std::error_code ec;
    fs::path backup;
    if (fs::exists(target, ec)) {
        const auto stamp = std::chrono::duration_cast<std::chrono::seconds>(
                               std::chrono::system_clock::now().time_since_epoch()).count();
        backup = backups / TitleName(application) / std::to_string(stamp);
        for (int n = 2; fs::exists(backup, ec); ++n)
            backup = backups / TitleName(application) / (std::to_string(stamp) + "-" + std::to_string(n));
        fs::create_directories(backup.parent_path(), ec);
        fs::rename(target, backup, ec);
        if (ec) {
            std::error_code undo;
            fs::remove_all(staging, undo);
            return fail("cannot back up the save: " + ec.message());
        }
    }
    fs::rename(staging, target, ec);
    if (ec) {
        std::error_code undo;
        if (!backup.empty()) fs::rename(backup, target, undo);
        fs::remove_all(staging, undo);
        return fail("cannot place the save: " + ec.message());
    }
    if (log)
        *log = what + (backup.empty() ? "" : ", the previous save kept in " + Utf8(backup));
    return {};
}

} // namespace Jadyx
