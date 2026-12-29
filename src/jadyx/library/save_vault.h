// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Save Guardian: past versions of every game's save, kept without the player doing anything. A
// version is one .zip (save_zip.h) named "<unix time>-<user>-<contents>.zip" in "<root>/<program
// id>", written whole and then renamed, in each root that is there: the app's own storage, and Dev
// Mode's D: which outlives an uninstall. Changing the size of that storage erases both, so what was
// last sent to the player's phone is remembered too, for the portal to say when saves are not there.
// Paths and clock come from outside: tested on a plain folder. Not thread safe.

#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace Jadyx {

class SaveVault {
public:
    struct Version {
        std::string id;       ///< File name without its extension.
        std::int64_t time{};  ///< Unix seconds.
        std::uint64_t bytes{};
        bool mine{};          ///< Kept from this user's save.
    };
    struct Status {
        std::size_t saves{};   ///< Games of this user with a version.
        std::size_t pending{}; ///< Of those, how many changed since they were last downloaded.
        std::int64_t downloaded{}; ///< When they last were; 0 for never.
    };
    /// Always kept, whatever their age, and one for each of the last days with any besides.
    static constexpr std::size_t KeepNewest = 10, KeepDays = 14;
    /// For one game: older versions go first, but never the newest two.
    static constexpr std::uint64_t MaxGameBytes = 512ull << 20;
    /// Left free on a volume; a version that does not fit is not kept there.
    static constexpr std::uint64_t SpaceMargin = 256ull << 20;

    /// `roots`: this install's own first, then any other that is there now. `user` is any text that
    /// tells this console's users apart.
    SaveVault(std::vector<std::filesystem::path> roots, const std::string& user);

    /// Keeps `save` as a version unless it holds what the newest one of this user does. Returns an
    /// error word ("no_save" for an empty or missing one); `added` tells whether there is a new one.
    std::string Keep(std::uint64_t application, const std::filesystem::path& save, std::int64_t now, bool* added = nullptr);
    /// Every version in any root, the newest first.
    std::vector<Version> List(std::uint64_t application) const;
    /// The version's .zip, from the first root whose copy is whole.
    std::string Read(std::uint64_t application, const std::string& id, std::string& zip) const;
    /// Whether this install has ever kept a version of the game: if not and there are versions, they
    /// are from before it was installed again.
    bool KnownHere(std::uint64_t application) const;

    Status GetStatus() const;
    /// The versions that would be in a download now, one for each game of this user.
    std::vector<std::pair<std::uint64_t, std::string>> Newest() const;
    void NoteDownloaded(const std::vector<std::pair<std::uint64_t, std::string>>& versions, std::int64_t now);

    /// "<unix time>-<8 hex>-<16 hex>": what an id from a browser must look like.
    static bool ValidId(const std::string& id);

private:
    std::filesystem::path Folder(const std::filesystem::path& root, std::uint64_t application) const;
    void Prune(std::uint64_t application) const;

    std::vector<std::filesystem::path> roots;
    std::string user;
};

/// Writes a version (or any archive of save_zip.h) as the save at `target`; the one there is moved
/// under `backups` as an import does (save_zip.h). Returns an error word; `target` is
/// unchanged on failure.
std::string RestoreSaveZip(const std::string& zip, std::uint64_t application, const std::filesystem::path& target,
                           const std::filesystem::path& backups, std::string* log = nullptr);

/// One .zip with the newest version of each game in a folder named after its program id: the portal's
/// Save tab takes it for any of them. What does not fit in an import is left out, the largest first,
/// and listed in `skipped`; `versions` comes back with what went in.
std::string BundleSaves(const SaveVault& vault, std::vector<std::pair<std::uint64_t, std::string>>& versions,
                        std::string& zip, std::vector<std::uint64_t>& skipped);

} // namespace Jadyx
