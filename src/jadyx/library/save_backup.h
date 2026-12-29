// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Save backup on the player's USB drive. Uninstalling the app erases LocalState, and the saves
// with it; a games folder on a USB drive outlives it. The games keep saving to LocalState as
// always (the core needs plain Win32 paths, and the drive is reached through WinRT only), and a
// copy of each game's save is kept in "<games folder>/Jadyx Saves/<program id>":
// - after a game ends, and for every save that changed since its copy when the library opens
//   (the app may have closed before it could copy);
// - before a game starts, a copy comes back when the game has no save here (after a reinstall).
// A save here always wins over its copy: a copy only replaces a missing or empty one.
// Save Guardian (save_vault.h) does the same without a drive, always on: past versions of every
// save, in the app's storage and on D: when it is there. A game with no save and no version made by
// this install gets back the last one D: has, from before the app was installed again.
// Restore, Backup and AdoptIfItHasSaves block on WinRT: never from the UI thread. Targets,
// Selected, Select and the catch-up's start and stop are fine there.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "jadyx/library/save_fingerprint.h"
#include "jadyx/library/save_vault.h"

namespace Jadyx::SaveBackup {

/// The folder on the drive, inside the games folder, that holds the copies.
inline constexpr std::wstring_view FolderName = L"Jadyx Saves";

/// The current user's save folder for `application`, the one the game opens; empty when there
/// is no user profile. Reading the profiles makes the default user when there is none.
std::filesystem::path GameSavePath(std::uint64_t application);

/// A games folder the player added, which can hold the copies.
struct Target {
    std::string token;  ///< Its FutureAccessList token (jadyx-games-...).
    std::wstring name;  ///< Its folder name, as the settings show it.
};
/// The games folders the player added, in the order they were added.
std::vector<Target> Targets();
/// The games folder that holds the copies; empty when the backup is off.
std::string Selected();
/// Turns the backup on (a games folder's token) or off (empty), and copies the saves that differ
/// from their copy in the background.
void Select(const std::string& token);
/// After the player adds a games folder: when no backup is on and that folder already holds
/// copies (a reinstall), it becomes the backup's folder.
void AdoptIfItHasSaves(const std::string& token);

/// What the save of `application` holds now; none without one. Works with the backup off.
std::optional<Fingerprint> SaveFingerprint(std::uint64_t application);

/// Before a game starts: when the game has no save here and the drive (or D:) has a copy, the copy
/// comes back. True when it did. Until its Backup the game's save is left to the game.
bool Restore(std::uint64_t application);
/// After a game ends (or its save was replaced): keeps its save as a version and copies it to the
/// drive when it changed.
void Backup(std::uint64_t application);
/// In the background: the same for every save of the current user.
void StartCatchUp();
/// Waits for the background copy (app exit).
void StopCatchUp();

/// Save Guardian for the portal. Error words, empty on success.
std::vector<SaveVault::Version> Versions(std::uint64_t application);
std::string ReadVersion(std::uint64_t application, const std::string& id, std::string& zip);
/// Puts a version back as the game's save; the one there becomes a version first.
std::string RestoreVersion(std::uint64_t application, const std::string& id);
SaveVault::Status GuardianStatus();
/// Every game's save in one .zip (BundleSaves), up to date.
std::string DownloadAll(std::string& zip, std::vector<std::pair<std::uint64_t, std::string>>& versions,
                        std::vector<std::uint64_t>& skipped);
/// Once the browser has it all.
void NoteDownloaded(const std::vector<std::pair<std::uint64_t, std::string>>& versions);

} // namespace Jadyx::SaveBackup
