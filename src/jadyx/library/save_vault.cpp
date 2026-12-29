// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/library/save_vault.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string_view>
#include <system_error>

#include "jadyx/library/save_zip.h"

namespace Jadyx {
namespace {
namespace fs = std::filesystem;

constexpr std::string_view Extension = ".zip";
constexpr std::size_t UserAt = 1, ContentsDigits = 16, UserDigits = 8;

std::uint64_t Hash(std::string_view data, std::uint64_t hash = 0xcbf29ce484222325ull) {
    for (const unsigned char c : data) hash = (hash ^ c) * 0x100000001b3ull; // FNV-1a
    return hash;
}

std::string Hex(std::uint64_t value, int digits) {
    char text[17];
    std::snprintf(text, sizeof(text), "%0*llx", digits, static_cast<unsigned long long>(value));
    return text;
}

std::string TitleName(std::uint64_t application) {
    char name[17];
    std::snprintf(name, sizeof(name), "%016llX", static_cast<unsigned long long>(application));
    return name;
}

bool AllHex(std::string_view text) {
    return !text.empty() && std::all_of(text.begin(), text.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

std::int64_t TimeOf(std::string_view id) {
    std::int64_t time{};
    std::from_chars(id.data(), id.data() + id.size(), time);
    return time;
}
std::string_view UserOf(std::string_view id) {
    return id.substr(id.size() - ContentsDigits - UserAt - UserDigits, UserDigits);
}
std::string_view ContentsOf(std::string_view id) { return id.substr(id.size() - ContentsDigits); }

/// What the archive holds, whenever it was made.
std::optional<std::uint64_t> ContentsHash(std::string_view zip) {
    std::vector<SaveZipEntry> entries;
    if (!ReadSaveZip(zip, entries)) return std::nullopt;
    std::uint64_t hash = Hash({});
    for (const auto& entry : entries) {
        hash = Hash(entry.name, hash);
        hash = Hash(std::string_view{"\0", 1}, hash);
        hash = Hash(std::to_string(entry.data.size()) + ":", hash);
        hash = Hash(entry.data, hash);
    }
    return hash;
}

bool ReadFile(const fs::path& path, std::string& data) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec || size > SaveMaxExportBytes * 2) return false;
    std::ifstream file{path, std::ios::binary};
    data.resize(static_cast<std::size_t>(size));
    return file && file.read(data.data(), static_cast<std::streamsize>(data.size()));
}

bool WriteFile(const fs::path& path, std::string_view data) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    auto part = path;
    part += ".part";
    {
        std::ofstream file{part, std::ios::binary | std::ios::trunc};
        file.write(data.data(), static_cast<std::streamsize>(data.size()));
        file.flush();
        if (!file) {
            file.close();
            fs::remove(part, ec);
            return false;
        }
    }
    fs::rename(part, path, ec);
    if (!ec) return true;
    fs::remove(part, ec);
    return false;
}

fs::path DownloadedPath(const fs::path& root) { return root / "downloaded.txt"; }

/// "<program id> <version id>" a line, after the time of the download.
std::pair<std::int64_t, std::map<std::uint64_t, std::string>> ReadDownloaded(const fs::path& root) {
    std::pair<std::int64_t, std::map<std::uint64_t, std::string>> result;
    std::string text;
    if (!ReadFile(DownloadedPath(root), text)) return result;
    std::istringstream lines{text};
    lines >> result.first;
    std::string title, id;
    while (lines >> title >> id) {
        std::uint64_t application{};
        if (std::from_chars(title.data(), title.data() + title.size(), application, 16).ec == std::errc{} &&
            SaveVault::ValidId(id))
            result.second[application] = id;
    }
    return result;
}

} // namespace

SaveVault::SaveVault(std::vector<fs::path> roots_, const std::string& user_)
    : roots{std::move(roots_)}, user{Hex(Hash(user_) & 0xFFFFFFFF, UserDigits)} {}

fs::path SaveVault::Folder(const fs::path& root, std::uint64_t application) const {
    return root / TitleName(application);
}

bool SaveVault::ValidId(const std::string& id) {
    constexpr std::size_t Tail = 1 + UserDigits + UserAt + ContentsDigits;
    if (id.size() <= Tail || id.size() > Tail + 12) return false;
    const auto time = std::string_view{id}.substr(0, id.size() - Tail);
    return std::all_of(time.begin(), time.end(), [](char c) { return c >= '0' && c <= '9'; }) &&
           id[time.size()] == '-' && AllHex(UserOf(id)) && id[id.size() - ContentsDigits - 1] == '-' &&
           AllHex(ContentsOf(id));
}

std::vector<SaveVault::Version> SaveVault::List(std::uint64_t application) const {
    std::map<std::string, Version> found;
    for (const auto& root : roots) {
        std::error_code ec;
        for (fs::directory_iterator it{Folder(root, application), ec}, end; !ec && it != end; it.increment(ec)) {
            if (it->path().extension() != Extension) continue;
            const auto stem = it->path().stem().u8string();
            const std::string id{stem.begin(), stem.end()};
            if (!ValidId(id)) continue;
            std::error_code size_error;
            const auto bytes = it->file_size(size_error);
            if (!size_error) found.try_emplace(id, Version{id, TimeOf(id), bytes, UserOf(id) == user});
        }
    }
    std::vector<Version> versions;
    for (auto& [id, version] : found) versions.push_back(std::move(version));
    std::sort(versions.begin(), versions.end(),
              [](const auto& a, const auto& b) { return a.time != b.time ? a.time > b.time : a.id > b.id; });
    return versions;
}

std::string SaveVault::Keep(std::uint64_t application, const fs::path& save, std::int64_t now, bool* added) {
    if (added) *added = false;
    std::string zip;
    if (const auto error = ExportSaveFolder(save, zip); !error.empty()) return error;
    const auto contents = ContentsHash(zip);
    if (!contents) return "archive";
    const auto versions = List(application);
    const auto newest = std::find_if(versions.begin(), versions.end(), [](const auto& v) { return v.mine; });
    std::string id;
    if (newest != versions.end() && ContentsOf(newest->id) == Hex(*contents, ContentsDigits)) {
        id = newest->id; // Still written where it is missing: D: may have just been set up.
    } else {
        // Never behind the newest, or a console whose clock went back would hide what is played now.
        const auto time = newest != versions.end() ? std::max(now, newest->time + 1) : std::max<std::int64_t>(now, 1);
        id = std::to_string(time) + "-" + user + "-" + Hex(*contents, ContentsDigits);
        if (added) *added = true;
    }
    bool kept = false;
    std::string error = "disk";
    for (const auto& root : roots) {
        const auto path = Folder(root, application) / (id + std::string{Extension});
        std::error_code ec;
        if (fs::file_size(path, ec) == zip.size() && !ec) {
            kept = true;
            continue;
        }
        fs::create_directories(path.parent_path(), ec);
        const auto space = fs::space(path.parent_path(), ec);
        if (!ec && space.available < zip.size() + SpaceMargin) {
            error = "space";
            continue;
        }
        kept |= WriteFile(path, zip);
    }
    if (!kept) {
        if (added) *added = false;
        return error;
    }
    Prune(application);
    return {};
}

void SaveVault::Prune(std::uint64_t application) const {
    // By user: one who plays every day never pushes out the versions of another.
    std::map<std::string, std::vector<Version>> users;
    for (auto& version : List(application)) users[std::string{UserOf(version.id)}].push_back(std::move(version));
    for (const auto& [name, versions] : users) {
        std::set<std::int64_t> days;
        std::uint64_t total = 0;
        for (std::size_t i = 0; i < versions.size(); ++i) {
            const auto& version = versions[i];
            // The newest of each of the last days there are versions of.
            const bool first_of_day = days.size() < KeepDays && days.insert(version.time / 86400).second;
            const bool wanted = i < KeepNewest || first_of_day;
            const bool fits = i < 2 || total + version.bytes <= MaxGameBytes;
            if (wanted && fits) {
                total += version.bytes;
                continue;
            }
            for (const auto& root : roots) {
                std::error_code ec;
                fs::remove(Folder(root, application) / (version.id + std::string{Extension}), ec);
            }
        }
    }
}

std::string SaveVault::Read(std::uint64_t application, const std::string& id, std::string& zip) const {
    if (!ValidId(id)) return "version";
    bool found = false;
    for (const auto& root : roots) {
        const auto path = Folder(root, application) / (id + std::string{Extension});
        std::error_code ec;
        if (!fs::exists(path, ec)) continue;
        found = true;
        if (!ReadFile(path, zip)) continue;
        const auto contents = ContentsHash(zip);
        if (contents && Hex(*contents, ContentsDigits) == ContentsOf(id)) return {};
    }
    zip.clear();
    return found ? "version_damaged" : "version";
}

bool SaveVault::KnownHere(std::uint64_t application) const {
    std::error_code ec;
    return !roots.empty() && fs::is_directory(Folder(roots.front(), application), ec);
}

std::vector<std::pair<std::uint64_t, std::string>> SaveVault::Newest() const {
    std::set<std::uint64_t> applications;
    for (const auto& root : roots) {
        std::error_code ec;
        for (fs::directory_iterator it{root, ec}, end; !ec && it != end; it.increment(ec)) {
            const auto stem = it->path().filename().u8string();
            const std::string name{stem.begin(), stem.end()};
            std::uint64_t application{};
            const auto parsed = std::from_chars(name.data(), name.data() + name.size(), application, 16);
            if (name.size() == 16 && parsed.ec == std::errc{} && parsed.ptr == name.data() + name.size())
                applications.insert(application);
        }
    }
    std::vector<std::pair<std::uint64_t, std::string>> result;
    for (const auto application : applications)
        for (const auto& version : List(application))
            if (version.mine) {
                result.emplace_back(application, version.id);
                break;
            }
    return result;
}

SaveVault::Status SaveVault::GetStatus() const {
    Status status;
    if (roots.empty()) return status;
    const auto [time, downloaded] = ReadDownloaded(roots.front());
    status.downloaded = time;
    for (const auto& [application, id] : Newest()) {
        ++status.saves;
        const auto last = downloaded.find(application);
        status.pending += last == downloaded.end() || ContentsOf(last->second) != ContentsOf(id);
    }
    return status;
}

void SaveVault::NoteDownloaded(const std::vector<std::pair<std::uint64_t, std::string>>& versions, std::int64_t now) {
    if (roots.empty()) return;
    auto [time, downloaded] = ReadDownloaded(roots.front());
    for (const auto& [application, id] : versions) downloaded[application] = id;
    std::string text = std::to_string(now) + "\n";
    for (const auto& [application, id] : downloaded) text += TitleName(application) + " " + id + "\n";
    (void)WriteFile(DownloadedPath(roots.front()), text);
}

std::string RestoreSaveZip(const std::string& zip, std::uint64_t application, const fs::path& target,
                           const fs::path& backups, std::string* log) {
    const auto fail = [&](const std::string& word, const std::string& why) {
        if (log) *log = why;
        return word;
    };
    std::vector<SaveZipEntry> entries;
    if (!ReadSaveZip(zip, entries) || entries.empty()) return fail("version_damaged", "not a whole archive");
    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);
    const auto space = fs::space(target.parent_path(), ec);
    if (!ec && space.available < zip.size() + (64ull << 20)) return fail("space", std::to_string(zip.size()) + " bytes needed");
    auto staging = target;
    staging += ".import";
    fs::remove_all(staging, ec);
    fs::create_directories(staging, ec);
    if (ec) return fail("disk", "cannot create the staging folder: " + ec.message());
    std::uint64_t files = 0;
    for (const auto& entry : entries) {
        auto path = staging / fs::path{std::u8string{entry.name.begin(), entry.name.end()}};
        path.make_preferred(); // a \\?\ path takes no '/'
        fs::create_directories(entry.name.ends_with('/') ? path : path.parent_path(), ec);
        if (!ec && !entry.name.ends_with('/')) {
            std::ofstream file{path, std::ios::binary | std::ios::trunc};
            file.write(entry.data.data(), static_cast<std::streamsize>(entry.data.size()));
            file.flush();
            if (!file) ec = std::make_error_code(std::errc::io_error);
            ++files;
        }
        if (ec) {
            const auto why = "cannot write " + entry.name + ": " + ec.message();
            fs::remove_all(staging, ec);
            return fail("disk", why);
        }
    }
    return PlaceSave(staging, application, target, backups, std::to_string(files) + " files", log);
}

std::string BundleSaves(const SaveVault& vault, std::vector<std::pair<std::uint64_t, std::string>>& versions,
                        std::string& zip, std::vector<std::uint64_t>& skipped) {
    struct Item {
        std::uint64_t application{};
        std::string id;
        std::uint64_t bytes{};
    };
    std::vector<Item> items;
    for (const auto& [application, id] : vault.Newest())
        for (const auto& version : vault.List(application))
            if (version.id == id) items.push_back({application, id, version.bytes});
    std::stable_sort(items.begin(), items.end(), [](const auto& a, const auto& b) { return a.bytes < b.bytes; });
    versions.clear();
    skipped.clear();
    zip.clear();
    SaveZipWriter writer;
    std::uint64_t bytes = 0;
    std::size_t files = 0;
    for (const auto& item : items) {
        std::string one;
        std::vector<SaveZipEntry> entries;
        // An import counts every file of the archive, whoever's it is.
        if (bytes + item.bytes > SaveMaxExportBytes || !vault.Read(item.application, item.id, one).empty() ||
            !ReadSaveZip(one, entries) || files + entries.size() > SaveMaxFiles) {
            skipped.push_back(item.application);
            continue;
        }
        const auto folder = TitleName(item.application) + "/";
        for (const auto& entry : entries) writer.Add(folder + entry.name, entry.data);
        bytes += item.bytes;
        files += entries.size();
        versions.emplace_back(item.application, item.id);
    }
    if (versions.empty()) return skipped.empty() ? "no_save" : "save_limit";
    zip = writer.Finish();
    return {};
}

} // namespace Jadyx
