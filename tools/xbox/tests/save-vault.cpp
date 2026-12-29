// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Save Guardian's versions on a real folder: what is kept, pruned, read back and restored, damaged
// copies, D: beside or instead of the app's storage, and the download with every save.

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include "jadyx/library/save_vault.h"
#include "jadyx/library/save_zip.h"

using namespace Jadyx;
namespace fs = std::filesystem;

namespace {
constexpr std::uint64_t Smash = 0x01006A800016E000ull, Other = 0x0100AAAABBBB0000ull;
constexpr std::int64_t Now = 1'800'000'000, Day = 86400;

void Check(bool ok, const char* what) {
    if (ok) return;
    std::printf("FAIL: %s\n", what);
    std::exit(1);
}
void Write(const fs::path& path, std::string_view data) {
    fs::create_directories(path.parent_path());
    std::ofstream{path, std::ios::binary}.write(data.data(), static_cast<std::streamsize>(data.size()));
}
std::string Read(const fs::path& path) {
    std::ifstream file{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{file}, {}};
}

void Versions(const fs::path& root) {
    const auto save = root / "save";
    SaveVault vault{{root / "own"}, "player"};
    bool added = false;
    Check(vault.Keep(Smash, save, Now, &added) == "no_save" && !added, "no save, no version");
    Check(!vault.KnownHere(Smash) && vault.GetStatus().saves == 0, "nothing known yet");
    Write(save / "system_data.bin", "ONE");
    Write(save / "replay" / fs::path{u8"r\u00e9.bin"}, std::string(70000, 'r'));
    Write(save / "blank", "");
    fs::create_directories(save / "empty");
    Check(vault.Keep(Smash, save, Now, &added).empty() && added, "first version");
    Check(vault.KnownHere(Smash), "known now");
    fs::last_write_time(save / "system_data.bin", fs::file_time_type::clock::now() + std::chrono::hours{1});
    Check(vault.Keep(Smash, save, Now + 60, &added).empty() && !added, "same contents, no version");
    Write(save / "system_data.bin", "TWO");
    // A clock that went back: still the newest.
    Check(vault.Keep(Smash, save, Now - 5000, &added).empty() && added, "changed contents, a version");
    auto list = vault.List(Smash);
    Check(list.size() == 2 && list[0].time == Now + 1 && list[1].time == Now && list[0].mine && list[0].bytes > 70000,
          "newest first");

    // The older one comes back whole, and the save it replaces is kept aside.
    std::string zip, log;
    Check(vault.Read(Smash, list[1].id, zip).empty(), "read a version");
    const auto target = root / "user" / "save";
    Write(target / "system_data.bin", "PLAYED");
    Write(target / "extra", "E");
    Check(RestoreSaveZip(zip, Smash, target, root / "replaced", &log).empty(), "restore");
    Check(Read(target / "system_data.bin") == "ONE" && Read(target / "replay" / fs::path{u8"r\u00e9.bin"}).size() == 70000 &&
              fs::exists(target / "blank") && fs::is_directory(target / "empty") && !fs::exists(target / "extra"),
          "the save as it was");
    Check(!fs::exists(root / "user" / "save.import"), "no staging left");
    const auto aside = fs::directory_iterator{root / "replaced" / "01006A800016E000"}->path();
    Check(Read(aside / "extra") == "E", "the replaced save is kept");
    // The same contents again, wherever they are: not a new version.
    Check(vault.Keep(Smash, save, Now + 90, &added).empty() && !added, "unchanged");

    // Damaged or made up: refused, and nothing is touched.
    auto broken = zip;
    broken[broken.size() / 2] ^= 1;
    Check(RestoreSaveZip(broken, Smash, target, root / "replaced") == "version_damaged", "a flipped bit");
    for (std::size_t cut = 0; cut < zip.size(); cut += 997)
        Check(RestoreSaveZip(zip.substr(0, cut), Smash, target, root / "replaced") == "version_damaged", "a cut archive");
    SaveZipWriter evil;
    evil.Add("../out", "X");
    Check(RestoreSaveZip(evil.Finish(), Smash, target, root / "replaced") == "version_damaged", "a path that leaves");
    Check(Read(target / "system_data.bin") == "ONE" && !fs::exists(root / "user" / "out"), "still the same save");
    for (const char* id : {"", "..", "1-2-3", "../../x-00000000-0000000000000000", "-00000000-0000000000000000",
                           "1800000000-0000000G-0000000000000000", "1800000000-00000000-0000000000000000.zip"})
        Check(!SaveVault::ValidId(id) && vault.Read(Smash, id, zip) == "version", "ids that are not ids");
    Check(vault.Read(Smash, "1800000000-00000000-0000000000000000", zip) == "version", "a version that is gone");
}

void TwoRoots(const fs::path& root) {
    const auto save = root / "save", own = root / "own", dev = root / "dev";
    Write(save / "a", "1");
    { SaveVault only{{own}, "p"}; Check(only.Keep(Smash, save, Now).empty(), "kept before D: was there"); }
    SaveVault vault{{own, dev}, "p"};
    bool added = true;
    Check(vault.Keep(Smash, save, Now + 10, &added).empty() && !added && vault.List(Smash).size() == 1, "one version, two copies");
    const auto id = vault.List(Smash)[0].id;
    const auto copy = dev / "01006A800016E000" / (id + ".zip");
    Check(fs::exists(copy), "D: catches up");
    // One copy damaged: the other is read; both damaged: said so.
    std::string zip;
    const auto whole = Read(copy);
    Write(own / "01006A800016E000" / (id + ".zip"), whole.substr(0, 20));
    Check(vault.Read(Smash, id, zip).empty() && zip == whole, "the whole copy is used");
    Write(copy, std::string(whole.size(), 'x'));
    Check(vault.Read(Smash, id, zip) == "version_damaged" && zip.empty(), "no whole copy");
    Write(copy, whole);
    // The app was removed: its storage is gone, D: is not, and the user is another one.
    fs::remove_all(own);
    SaveVault again{{own, dev}, "q"};
    Check(!again.KnownHere(Smash) && again.List(Smash).size() == 1 && !again.List(Smash)[0].mine, "versions from before");
    Check(again.GetStatus().saves == 0 && again.Newest().empty(), "none is this user's yet");
}

void Pruning(const fs::path& root) {
    const auto save = root / "save";
    SaveVault vault{{root / "own"}, "p"}, guest{{root / "own"}, "g"};
    Write(save / "a", "guest");
    Check(guest.Keep(Smash, save, Now - 400 * Day).empty(), "guest's version");
    // 40 days, five sessions a day.
    for (int day = 0; day < 40; ++day)
        for (int n = 0; n < 5; ++n) {
            Write(save / "a", std::to_string(day * 10 + n));
            Check(vault.Keep(Smash, save, Now / Day * Day + day * Day + n * 3600).empty(), "session");
        }
    const auto list = vault.List(Smash);
    std::size_t mine = 0;
    for (const auto& version : list) mine += version.mine;
    // The newest ten are two days of five; twelve more days have one each.
    Check(mine == SaveVault::KeepNewest + SaveVault::KeepDays - 2, "newest ten and one a day for fourteen days");
    Check(list.size() == mine + 1, "another user's version stays");
    Check(list[mine - 1].time == Now / Day * Day + 26 * Day + 4 * 3600, "each day's last");
}

void Download(const fs::path& root) {
    SaveVault vault{{root / "own"}, "p"};
    std::vector<std::pair<std::uint64_t, std::string>> versions;
    std::vector<std::uint64_t> skipped;
    std::string zip;
    Check(BundleSaves(vault, versions, zip, skipped) == "no_save", "nothing to download");
    Write(root / "smash" / "system_data.bin", "S");
    Write(root / "other" / "slot" / "1", "OTHER");
    Check(vault.Keep(Smash, root / "smash", Now).empty() && vault.Keep(Other, root / "other", Now).empty(), "two games");
    auto status = vault.GetStatus();
    Check(status.saves == 2 && status.pending == 2 && status.downloaded == 0, "both only on the console");
    Check(BundleSaves(vault, versions, zip, skipped).empty() && versions.size() == 2 && skipped.empty(), "bundle");
    std::vector<SaveZipEntry> entries;
    Check(ReadSaveZip(zip, entries), "bundle reads back");
    std::string names;
    for (const auto& entry : entries) names += entry.name + "=" + std::string{entry.data} + " ";
    Check(names == "01006A800016E000/system_data.bin=S 0100AAAABBBB0000/slot/= 0100AAAABBBB0000/slot/1=OTHER ", "a folder a game");
    vault.NoteDownloaded(versions, Now + 5);
    status = vault.GetStatus();
    Check(status.pending == 0 && status.downloaded == Now + 5, "on the phone");
    Write(root / "smash" / "system_data.bin", "S2");
    Check(vault.Keep(Smash, root / "smash", Now + 10).empty() && vault.GetStatus().pending == 1, "played since");
    // Back to what the phone has: nothing to download.
    Write(root / "smash" / "system_data.bin", "S");
    Check(vault.Keep(Smash, root / "smash", Now + 20).empty() && vault.GetStatus().pending == 0, "the phone has this one");
}
} // namespace

int main(int argc, char** argv) {
    const auto root = fs::temp_directory_path() / "jadyx-save-vault";
    fs::remove_all(root);
    Versions(root / "versions");
    TwoRoots(root / "roots");
    Pruning(root / "prune");
    Download(root / "download");
    if (argc > 1) { // Leaves a bundle for another program to read.
        SaveVault vault{{root / "download" / "own"}, "p"};
        std::vector<std::pair<std::uint64_t, std::string>> versions;
        std::vector<std::uint64_t> skipped;
        std::string zip;
        Check(BundleSaves(vault, versions, zip, skipped).empty(), "bundle");
        Write(argv[1], zip);
    }
    fs::remove_all(root);
    std::printf("PASS: save versions kept, pruned, restored, damaged copies, D:, download of every save\n");
    return 0;
}
