// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/storage/nsp_upload.h"
#include "jadyx/storage/solid_nsz.h"
#include "jadyx/storage/storage_location.h"
#include <windows.h>
#include <fileapifromapp.h>
#include <openssl/rand.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <vector>

namespace Jadyx {
namespace {
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
std::uint64_t Elapsed(Clock::time_point start) {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count());
}
namespace fs = std::filesystem;

struct File {
    HANDLE handle{INVALID_HANDLE_VALUE};
    File(const fs::path& path, DWORD access, DWORD mode) {
        CREATEFILE2_EXTENDED_PARAMETERS parameters{};
        parameters.dwSize = sizeof(parameters);
        parameters.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
        handle = CreateFile2FromAppW(path.c_str(), access, FILE_SHARE_READ, mode, &parameters);
        if (handle == INVALID_HANDLE_VALUE) throw std::runtime_error("disk");
    }
    ~File() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
    void Seek(std::uint64_t offset) {
        LARGE_INTEGER position{}; position.QuadPart = static_cast<LONGLONG>(offset);
        if (!SetFilePointerEx(handle, position, nullptr, FILE_BEGIN)) throw std::runtime_error("disk");
    }
    void Truncate(std::uint64_t offset) { Seek(offset); if (!SetEndOfFile(handle)) throw std::runtime_error("disk"); }
    void Write(const char* bytes, std::size_t length) {
        while (length) {
            DWORD written{};
            const auto count = static_cast<DWORD>((std::min)(length, std::size_t{1 << 20}));
            if (!WriteFile(handle, bytes, count, &written, nullptr) || !written) throw std::runtime_error("disk");
            bytes += written; length -= written;
        }
    }
    bool ReadAt(std::uint64_t offset, void* bytes, std::size_t length) const {
        auto* out = static_cast<char*>(bytes);
        while (length) {
            OVERLAPPED at{};
            at.Offset = static_cast<DWORD>(offset); at.OffsetHigh = static_cast<DWORD>(offset >> 32);
            DWORD count{};
            if (!ReadFile(handle, out, static_cast<DWORD>((std::min)(length, std::size_t{8 << 20})), &count, &at) || !count) return false;
            out += count; length -= count; offset += count;
        }
        return true;
    }
    void Flush() { if (!FlushFileBuffers(handle)) throw std::runtime_error("disk"); }
    BY_HANDLE_FILE_INFORMATION Identity() const {
        BY_HANDLE_FILE_INFORMATION identity{};
        if (!GetFileInformationByHandle(handle, &identity)) throw std::runtime_error("disk");
        return identity;
    }
};

std::uint64_t FileId(const BY_HANDLE_FILE_INFORMATION& info) {
    return (std::uint64_t{info.nFileIndexHigh} << 32) | info.nFileIndexLow;
}

fs::path Filename(const std::string& name) {
    return fs::path{std::u8string{name.begin(), name.end()}};
}

/// A content upload tagged "save:<application>" is a save archive, not a package.
bool SaveTag(const std::string& tag) {
    return tag.starts_with("save:");
}

/// One tagged "shaders:<application>" is a game's shader list.
bool ShadersTag(const std::string& tag) {
    return tag.starts_with("shaders:");
}

bool ValidName(const std::string& name, bool system_files = false, const std::string& tag = {}) {
    if (name.size() < 5 || name.size() > 200 || name.back() == ' ' || name.back() == '.') return false;
    for (const unsigned char c : name)
        if (c < 32 || std::string_view{"/\\:<>\"|?*"}.find(static_cast<char>(c)) != std::string_view::npos) return false;
    if (name.find("..") != std::string::npos) return false;
    auto lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const bool allowed = system_files ? lower.ends_with(".zip") || lower.ends_with(".nca") || lower=="prod.keys" || lower=="title.keys"
                         : SaveTag(tag) ? lower.ends_with(".zip") || lower.ends_with(".7z") || lower.ends_with(".rar")
                         : ShadersTag(tag) ? lower.ends_with(".bin")
                                        : lower.ends_with(".nsp") || lower.ends_with(".xci") || lower.ends_with(".nro") ||
                                          lower.ends_with(".nsz") || lower.ends_with(".xcz") || lower.ends_with(".nca");
    if (!allowed) return false;
    const auto stem = lower.substr(0, lower.find('.'));
    if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul" ||
        (stem.size() == 4 && (stem.starts_with("com") || stem.starts_with("lpt")) && stem[3] >= '0' && stem[3] <= '9')) return false;
    try { return Filename(name).native().size() <= 100; } catch (...) { return false; }
}

bool ValidTag(const std::string& tag) {
    return tag.size() <= 64 && tag.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyz:") == std::string::npos;
}

bool Hex(const std::string& value, std::size_t size) {
    return value.size() == size && value.find_first_not_of("0123456789abcdef") == std::string::npos;
}

std::string Id() {
    std::array<unsigned char, 16> bytes{};
    if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) throw std::runtime_error("random");
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    for (auto byte : bytes) { result += hex[byte >> 4]; result += hex[byte & 15]; }
    return result;
}

std::uint64_t Free(const fs::path& path) {
    std::error_code error;
    const auto space = fs::space(path, error);
    return error ? 0 : space.available;
}
} // namespace

struct NspUpload::Impl {
    fs::path games, folder, payload; ///< Internal destination; the checkpoints always stay in `folder`.
    mutable std::mutex mutex;
    std::mutex operation; ///< One at a time of all but Append, whose blocks `receiving` counts.
    UploadSnapshot info;
    std::uint64_t generation{}, file_id{};
    DWORD volume{};
    std::stop_source cancellation;
    bool system_files{}, consume{}, developer{};

    // Blocks received or on their way, by offset. All under `mutex`, but `output` is only touched by
    // the thread that set `writing`, or while no block is being received.
    struct Block {
        std::unique_ptr<char[]> bytes; ///< Null while it is being received.
        std::size_t length{};
    };
    /// Beyond this, a connection whose block waits for the disk waits with it.
    static constexpr std::uint64_t MaxBacklog = 48ULL << 20;
    std::map<std::uint64_t, Block> blocks;
    std::uint64_t backlog{}; ///< Bytes of the complete ones.
    std::uint64_t durable{}; ///< The last checkpoint's offset.
    unsigned receiving{};
    bool writing{};
    std::condition_variable written;
    std::unique_ptr<File> output;

    /// Writes the blocks that are next in the file. With `mutex` held; released around the disk.
    void Write(std::unique_lock<std::mutex>& lock, UploadPerformance& performance) {
        if (writing) return; // The thread doing it takes the new one as well.
        writing = true;
        try {
            for (auto next = blocks.find(info.offset); next != blocks.end() && next->second.bytes;
                 next = blocks.find(info.offset)) {
                const Block block = std::move(next->second);
                blocks.erase(next);
                const auto offset = info.offset;
                // With nothing else on its way there is time to spare: each answer is durable then.
                const bool save = offset + block.length - durable >= Durable || (blocks.empty() && receiving <= 1);
                lock.unlock();
                auto at = Clock::now();
                try {
                    if (!output) { output = std::make_unique<File>(Payload(), GENERIC_WRITE, OPEN_EXISTING); output->Truncate(offset); }
                    output->Write(block.bytes.get(), block.length);
                    performance.write_us += Elapsed(at);
                    at = Clock::now();
                    if (save) output->Flush(); // The checkpoint never leads the data.
                    performance.flush_us += Elapsed(at);
                } catch (...) { lock.lock(); backlog -= block.length; throw; }
                lock.lock();
                backlog -= block.length;
                info.offset = offset + block.length;
                written.notify_all();
                at = Clock::now();
                if (save) {
                    try { Checkpoint(); } catch (...) { info.offset = offset; throw; }
                    performance.checkpoint_us += Elapsed(at);
                }
            }
        } catch (...) { // Where the file stands is unknown: opened again, it is cut at `offset`.
            output.reset();
            writing = false;
            written.notify_all();
            throw;
        }
        writing = false;
        written.notify_all();
    }
    /// Replaces a solid NSZ by one of blocks, which can be read; anything else stays as it is. Alone
    /// with the payload (Finalize). An error as the page knows it, or empty.
    std::string Unpack() {
        const auto source = Payload(), target = UnpackingFor(OnDeveloper());
        std::error_code ignored;
        SolidNsz::Result result{};
        BY_HANDLE_FILE_INFORMATION identity{};
        std::uint64_t length{};
        {
            const File input{source, GENERIC_READ, OPEN_EXISTING};
            const auto read = [&](std::uint64_t offset, void* bytes, std::size_t count) { return input.ReadAt(offset, bytes, count); };
            const auto plan = SolidNsz::Open(read, info.length);
            if (!plan) return {}; // Not one: the validator judges it.
            length = plan->size;
            if (Free(Games()) < length + StorageReserveFor(Games())) return "space";
            { std::lock_guard lock{mutex}; info.unpacked = 0; info.unpack_total = length; }
            File made{target, GENERIC_WRITE, CREATE_ALWAYS};
            result = SolidNsz::Convert(read, *plan,
                [&](const void* bytes, std::size_t count) {
                    try { made.Write(static_cast<const char*>(bytes), count); return true; } catch (...) { return false; }
                },
                [&](std::uint64_t done) { std::lock_guard lock{mutex}; info.unpacked = done; }, cancellation.get_token());
            if (result == SolidNsz::Result::Done) { made.Flush(); identity = made.Identity(); }
        }
        { std::lock_guard lock{mutex}; info.unpacked = info.unpack_total = 0; }
        if (result != SolidNsz::Result::Done) {
            fs::remove(target, ignored);
            return result == SolidNsz::Result::Interrupted ? "interrupted" : result == SolidNsz::Result::Write ? "disk" : "incomplete";
        }
        // The original goes only now. The copy takes its place under the same upload.
        fs::remove(source);
        if (!MoveFileFromAppW(target.c_str(), source.c_str())) return "disk";
        std::lock_guard lock{mutex};
        file_id = FileId(identity); volume = identity.dwVolumeSerialNumber;
        info.source_length = info.length;
        info.length = info.offset = info.received = length;
        Checkpoint();
        return {};
    }
    /// Forgets the blocks no connection is filling, and makes what is written durable. With
    /// `mutex` held and nobody writing.
    void Rest() {
        std::erase_if(blocks, [](const auto& item) { return item.second.bytes != nullptr; });
        backlog = 0;
        info.received = info.offset;
        const auto open = std::move(output);
        if (!open || info.offset == durable) return;
        open->Flush();
        Checkpoint();
    }

    explicit Impl(fs::path games_, bool system_files_, fs::path temporary, bool consume_, bool developer_) :
        games{std::move(games_)},
        folder{temporary.empty() ? games.parent_path() / "jadyx/transfers/nsp" : std::move(temporary)},
        payload{folder / "payload.part"}, system_files{system_files_}, consume{consume_}, developer{developer_} {
        fs::create_directories(games);
        fs::create_directories(folder);
        Recover();
    }
    fs::path GamesFor(bool on_developer) const { return on_developer ? DeveloperGames() : games; }
    fs::path PayloadFor(bool on_developer) const {
        // Content and game uploads may both be pending on D:, so each keeps its own payload.
        return on_developer ? (consume ? DeveloperContentTransfers() : DeveloperTransfers()) / "payload.part"
                            : payload;
    }
    /// Where a solid NSZ is made readable, next to its payload.
    fs::path UnpackingFor(bool on_developer) const {
        auto path = PayloadFor(on_developer);
        path += ".blocks";
        return path;
    }
    bool OnDeveloper() const { return info.destination == "developer"; }
    fs::path Games() const { return GamesFor(OnDeveloper()); }
    fs::path Payload() const { return PayloadFor(OnDeveloper()); }
    void Checkpoint() {
        const Json json{{"version", 1}, {"generation", generation + 1}, {"id", info.id},
            {"name", info.name}, {"fingerprint", info.fingerprint}, {"tag", info.tag}, {"length", info.length},
            {"offset", info.offset}, {"phase", info.phase}, {"file_id", file_id}, {"volume", volume},
            {"destination", info.destination}, {"source_length", info.source_length}};
        const auto bytes = json.dump();
        const auto temporary = folder / "checkpoint.tmp";
        { File out{temporary, GENERIC_WRITE, CREATE_ALWAYS}; out.Write(bytes.data(), bytes.size()); out.Flush(); }
        const auto target = folder / ((generation + 1) % 2 ? "checkpoint1.json" : "checkpoint0.json");
        std::error_code error;
        fs::remove(target, error); // The other generation remains intact until this one is published.
        fs::rename(temporary, target);
        ++generation;
        durable = info.offset;
    }
    void Recover() {
        for (const auto* name : {"checkpoint0.json", "checkpoint1.json"}) {
            try {
                const auto path = folder / name;
                if (!fs::exists(path) || fs::file_size(path) > 8192) continue;
                std::ifstream input{path};
                const auto json = Json::parse(input);
                const auto next = json.at("generation").get<std::uint64_t>();
                const auto length = json.at("length").get<std::uint64_t>();
                const auto offset = json.at("offset").get<std::uint64_t>();
                const auto filename = json.at("name").get<std::string>();
                const auto id = json.at("id").get<std::string>();
                const auto fingerprint = json.at("fingerprint").get<std::string>();
                const auto tag = json.value("tag", std::string{});
                const auto destination = json.value("destination", std::string{"internal"});
                const bool on_developer = destination == "developer";
                if ((destination != "internal" && !on_developer) || (on_developer && !developer)) continue;
                const auto target_games = GamesFor(on_developer);
                const auto data_path = PayloadFor(on_developer);
                if (json.at("version") != 1 || next <= generation || !ValidName(filename,system_files,tag) || !ValidTag(tag) ||
                    !Hex(id, 32) || !Hex(fingerprint, 64) || !length || length > MaxLength || offset > length) continue;
                const auto identity = json.at("file_id").get<std::uint64_t>();
                const auto serial = json.at("volume").get<DWORD>();
                // A consumed payload is deleted only after its completion checkpoint.
                bool published = consume && json.at("phase") == "complete";
                // A game deleted since its upload is not published any more, and opening it would throw.
                std::error_code missing;
                if (!consume && (json.at("phase") == "publishing" || json.at("phase") == "complete") &&
                    fs::exists(target_games / Filename(filename), missing)) {
                    try {
                        File target{target_games / Filename(filename), GENERIC_READ, OPEN_EXISTING};
                        const auto target_id = target.Identity();
                        published = FileId(target_id) == identity && target_id.dwVolumeSerialNumber == serial &&
                            ((std::uint64_t{target_id.nFileSizeHigh} << 32) | target_id.nFileSizeLow) == length;
                    } catch (...) {}
                }
                if (!published) {
                    if (!fs::exists(data_path) || fs::file_size(data_path) < offset) continue;
                    File data{data_path,GENERIC_READ,OPEN_EXISTING};
                    const auto data_id=data.Identity();
                    if (FileId(data_id) != identity || data_id.dwVolumeSerialNumber != serial) continue;
                }
                info = {.id=id, .name=filename, .fingerprint=fingerprint,
                    .phase=published ? "complete" : "paused", .tag=tag, .destination=destination, .length=length, .offset=offset,
                    .received=offset, .source_length=json.value("source_length", std::uint64_t{})};
                generation = next; file_id = identity; volume = serial; durable = offset;
            } catch (...) {} // Try the independent older checkpoint; never trust a partial JSON write.
        }
        { std::error_code ignored; for (const bool on : {false, true}) fs::remove(UnpackingFor(on), ignored); }
        if (consume && info.phase == "complete") { std::error_code ignored; fs::remove(Payload(), ignored); }
        std::error_code absent;
        // Its checkpoints are gone: a payload left on D: is offered for discarding like an internal one.
        if (info.id.empty() && developer && !fs::exists(payload, absent) && fs::exists(PayloadFor(true), absent))
            info.destination = "developer";
        if (info.id.empty() && fs::exists(Payload(), absent)) {
            info.id=Id(); info.phase="paused"; info.error="recovery";
        } else if (info.id.empty()) {
            // Nothing left to resume: drop the checkpoints so later starts do not read them again.
            std::error_code ignored;
            fs::remove(folder / "checkpoint0.json", ignored);
            fs::remove(folder / "checkpoint1.json", ignored);
        }
        if (!info.id.empty() && info.phase != "complete" && info.error != "recovery") {
            try { File file{Payload(), GENERIC_WRITE, OPEN_EXISTING}; file.Truncate(info.offset); }
            catch (...) { info.error = "disk"; }
        }
    }
};

NspUpload::NspUpload(fs::path games, bool system_files, fs::path temporary, bool consume, bool developer) :
    impl{std::make_unique<Impl>(std::move(games),system_files,std::move(temporary),consume,developer)} {}
NspUpload::~NspUpload() { Cancel(); }

UploadSnapshot NspUpload::Snapshot() const {
    UploadSnapshot result;
    { std::lock_guard lock{impl->mutex}; result = impl->info; }
    result.free_bytes = Free(impl->games);
    if (impl->developer && DeveloperStorageAvailable()) {
        result.developer_available = true;
        // What games can still take there: app updates keep their reserve.
        const auto space = Free(DeveloperFiles()), reserve = StorageReserveFor(DeveloperFiles());
        result.developer_free_bytes = space > reserve ? space - reserve : 0;
    }
    return result;
}

bool NspUpload::SetAvailable(bool enabled) {
    std::lock_guard lock{impl->mutex};
    impl->info.available = enabled;
    return !impl->info.busy;
}
bool NspUpload::BlockForLocalOperation() {
    std::lock_guard lock{impl->mutex};
    if (impl->info.busy) return false;
    impl->info.available = false;
    return true;
}
void NspUpload::Cancel() { impl->cancellation.request_stop(); }
void NspUpload::Suspend() {
    Cancel();
    std::lock_guard operation{impl->operation};
    std::unique_lock lock{impl->mutex};
    impl->written.wait(lock, [&] { return !impl->receiving; });
    try { impl->Rest(); } catch (...) {} // Resumes from the last checkpoint instead.
    impl->info.available = impl->info.busy = false;
    if (!impl->info.id.empty() && impl->info.phase != "complete") impl->info.phase = "paused";
}
void NspUpload::Resume() {
    std::lock_guard operation{impl->operation};
    std::lock_guard lock{impl->mutex};
    impl->cancellation = std::stop_source{};
}

UploadResult NspUpload::Create(std::string name, std::string fingerprint, std::uint64_t length, std::string tag,
                              bool developer) {
    if (!ValidName(name,impl->system_files,tag) || !Hex(fingerprint, 64) || !ValidTag(tag) || !length || length > MaxLength) return {400, "file"};
    if (developer && !impl->developer) return {400, "destination"};
    std::unique_lock operation{impl->operation, std::try_to_lock};
    if (!operation.owns_lock()) return {409, "busy"};
    std::lock_guard lock{impl->mutex};
    if (impl->receiving) return {409, "busy"};
    if (!impl->info.available || impl->cancellation.stop_requested()) return {409, "busy"};
    if ((!impl->info.id.empty() && impl->info.phase != "complete") || !impl->info.error.empty()) return {409, "partial"};
    try {
        const auto games = impl->GamesFor(developer);
        const auto payload = impl->PayloadFor(developer);
        if (developer) {
            std::error_code ec;
            if (!DeveloperStorageAvailable()) return {409, "destination"};
            fs::create_directories(games, ec);
            if (!ec) fs::create_directories(payload.parent_path(), ec);
            if (ec) return {409, "destination"};
        }
        if (!impl->consume && fs::exists(games / Filename(name))) return {409, "exists"};
        // A consumed package is copied once more while it is installed.
        if (Free(games) < (impl->consume ? 2 * length : length) + StorageReserveFor(games)) return {507, "space"};
        // Previous complete state is cleared only after its destination has been published.
        for (const auto* checkpoint : {"checkpoint0.json", "checkpoint1.json", "checkpoint.tmp"})
            fs::remove(impl->folder / checkpoint);
        impl->generation = 0;
        impl->output.reset(); impl->blocks.clear(); impl->backlog = 0;
        File file{payload, GENERIC_WRITE, CREATE_ALWAYS};
        const auto identity = file.Identity();
        impl->file_id = FileId(identity); impl->volume = identity.dwVolumeSerialNumber;
        impl->info = {.id=Id(), .name=std::move(name), .fingerprint=std::move(fingerprint),
            .phase="receiving", .tag=std::move(tag), .destination=developer ? "developer" : "internal",
            .length=length, .busy=true, .available=true};
        file.Flush(); impl->Checkpoint();
        return {201, {}};
    } catch (...) { impl->info.busy=false; impl->info.error="disk"; return {507, "disk"}; }
}

UploadResult NspUpload::Append(const std::string& id, std::uint64_t offset, std::uint64_t length, const UploadReader& reader) {
    if (!length || length > MaxChunk) return {413, "chunk"};
    std::unique_lock lock{impl->mutex};
    auto& info = impl->info;
    auto& blocks = impl->blocks;
    if (id != info.id || id.empty()) return {404, "upload"};
    if (info.error == "recovery") return {409,"recovery"};
    if (!info.available || impl->cancellation.stop_requested() ||
        info.phase == "ready" || info.phase == "validating" || info.phase == "complete") return {409, "busy"};
    if (offset < info.offset || offset >= info.length || length > info.length - offset) return {409, "offset"};
    // Ahead of its turn, among blocks of whole MiB.
    if (offset != info.offset && ((offset - info.offset) % (1U << 20) || offset + length - info.offset > Window)) return {409, "offset"};
    // A block that waits here from a connection that went away gives way to the new one.
    for (auto it = blocks.begin(); it != blocks.end();) {
        if (it->first >= offset + length || it->first + it->second.length <= offset) { ++it; continue; }
        if (!it->second.bytes) return {409, "busy"};
        impl->backlog -= it->second.length; info.received -= it->second.length;
        it = blocks.erase(it);
    }
    blocks[offset].length = static_cast<std::size_t>(length);
    ++impl->receiving;
    info.busy=true; info.phase="receiving"; info.error.clear();
    lock.unlock();

    const auto started=Clock::now();
    UploadPerformance performance;
    std::string error;
    std::uint64_t received{}, told{};
    const auto tell=[&] { // With the lock.
        info.received += received - told; told = received;
    };
    try {
        const auto games = impl->Games();
        if (Free(games) < length + StorageReserveFor(games)) throw std::runtime_error("space");
        // Not cleared first: every byte is received.
        std::unique_ptr<char[]> bytes{new char[static_cast<std::size_t>(length)]};
        const bool read = reader([&](const char* data, std::size_t count) {
            ++performance.reader_calls;
            if (impl->cancellation.stop_requested() || count > length - received) return false;
            std::copy_n(data, count, bytes.get() + received);
            received += count;
            if (received - told >= (1U << 20)) { std::lock_guard guard{impl->mutex}; tell(); }
            return true;
        });
        if (!read || received != length || impl->cancellation.stop_requested()) throw std::runtime_error("interrupted");
        lock.lock();
        tell();
        blocks.at(offset).bytes = std::move(bytes);
        impl->backlog += length;
        impl->Write(lock, performance);
        impl->written.wait(lock, [&] { return !impl->writing || impl->backlog <= Impl::MaxBacklog; });
        if (!--impl->receiving) impl->written.notify_all();
        if (offset + length <= info.offset) {
            performance.total_us=Elapsed(started);
            performance.bytes=length; performance.confirmed_offset=offset+length;
            info.performance=performance;
        }
        return {};
    } catch (const std::exception& e) { error=e.what(); }
    catch (...) { error="disk"; }
    if (error != "interrupted" && error != "space") error = "disk";
    if (!lock.owns_lock()) lock.lock();
    --impl->receiving;
    if (const auto mine = blocks.find(offset); mine != blocks.end()) {
        if (mine->second.bytes) impl->backlog -= mine->second.length;
        blocks.erase(mine);
    }
    info.received -= (std::min)(info.received, told);
    // The other connections go on; the last one leaves everything ready to be resumed.
    if (!impl->receiving && !impl->writing) {
        try {
            impl->Rest();
            File{impl->Payload(), GENERIC_WRITE, OPEN_EXISTING}.Truncate(info.offset);
        } catch (...) { error = "disk"; impl->output.reset(); }
        info.busy=false; info.phase="paused"; info.error=error;
    }
    if (!impl->receiving) impl->written.notify_all();
    return {error == "interrupted" ? 400 : 507, error};
}

UploadResult NspUpload::Discard(const std::string& id) {
    std::unique_lock operation{impl->operation, std::try_to_lock};
    if (!operation.owns_lock()) return {409, "busy"};
    std::lock_guard lock{impl->mutex};
    if (impl->receiving) return {409, "busy"};
    if (id != impl->info.id) return {404, "upload"};
    try {
        impl->output.reset(); impl->blocks.clear(); impl->backlog = 0; impl->durable = 0;
        fs::remove(impl->Payload());
        for (const auto* file : {"checkpoint0.json", "checkpoint1.json", "checkpoint.tmp"}) fs::remove(impl->folder / file);
        const bool available=impl->info.available;
        impl->info = {}; impl->info.available=available; impl->generation=0;
        return {};
    } catch (...) { return {507, "disk"}; }
}

UploadResult NspUpload::Pause(const std::string& id) {
    std::unique_lock operation{impl->operation, std::try_to_lock};
    if (!operation.owns_lock()) return {409, "busy"};
    std::lock_guard lock{impl->mutex};
    if (impl->receiving) return {409, "busy"};
    if (id.empty() || id != impl->info.id) return {404, "upload"};
    if (impl->info.error == "recovery") return {409,"recovery"};
    if (impl->info.phase == "validating" || impl->info.phase == "complete") return {409, "busy"};
    impl->info.phase="paused"; impl->info.busy=false;
    try { impl->Rest(); } catch (...) { impl->info.error="disk"; return {507, "disk"}; }
    return {};
}
UploadResult NspUpload::Ready(const std::string& id) {
    std::unique_lock operation{impl->operation, std::try_to_lock};
    if (!operation.owns_lock()) return {409, "busy"};
    std::lock_guard lock{impl->mutex};
    if (impl->receiving) return {409, "busy"};
    if (id.empty() || id != impl->info.id) return {404, "upload"};
    if (impl->info.error == "recovery") return {409,"recovery"};
    if (!impl->info.available || impl->info.offset != impl->info.length ||
        impl->info.phase == "validating" || impl->info.phase == "complete") return {409, "offset"};
    try { impl->Rest(); } catch (...) { impl->info.error="disk"; return {507, "disk"}; }
    impl->info.phase="ready"; impl->info.busy=true; impl->info.error.clear();
    return {};
}
UploadResult NspUpload::Rename(const std::string& id, std::string name) {
    if (!ValidName(name,impl->system_files)) return {400, "file"};
    std::unique_lock operation{impl->operation, std::try_to_lock};
    if (!operation.owns_lock()) return {409, "busy"};
    std::lock_guard lock{impl->mutex};
    if (impl->receiving) return {409, "busy"};
    if (id.empty() || id != impl->info.id) return {404, "upload"};
    if (impl->info.error == "recovery") return {409,"recovery"};
    if (impl->info.phase == "validating" || impl->info.phase == "ready" || impl->info.phase == "complete") return {409, "busy"};
    try {
        if (!impl->consume && fs::exists(impl->Games() / Filename(name))) return {409, "exists"};
        impl->Rest();
        const auto previous=impl->info.name;
        impl->info.name=std::move(name);
        try { impl->Checkpoint(); } catch (...) { impl->info.name=previous; throw; }
        return {};
    } catch (...) { return {507, "disk"}; }
}

std::string NspUpload::Finalize(const NspValidator& validate) {
    std::lock_guard operation{impl->operation};
    {
        std::lock_guard lock{impl->mutex};
        if (impl->info.phase != "ready") return "interrupted";
        impl->info.phase="validating";
    }
    std::string error;
    try {
        if (!impl->system_files && !SaveTag(impl->info.tag) && !ShadersTag(impl->info.tag)) error=impl->Unpack();
        if (error.empty()) error=validate(impl->Payload(), impl->cancellation.get_token());
        if (impl->cancellation.stop_requested()) error="interrupted";
        if (error.empty() && impl->consume) {
            std::lock_guard lock{impl->mutex};
            impl->info.phase="complete"; impl->info.busy=false;
            // Installed: a crash before the removal deletes the payload on recovery.
            try { impl->Checkpoint(); } catch (...) {}
            std::error_code ignored;
            fs::remove(impl->Payload(), ignored);
            return {};
        }
        if (error.empty()) {
            std::lock_guard lock{impl->mutex};
            const auto target=impl->Games() / Filename(impl->info.name);
            if (fs::exists(target)) error="exists";
            else {
                impl->info.phase="publishing"; impl->Checkpoint();
                // Win32 move without replace: never overwrite a file that arrived since the check.
                if (!MoveFileFromAppW(impl->Payload().c_str(), target.c_str())) {
                    const auto failure=GetLastError();
                    error=(failure == ERROR_ALREADY_EXISTS || failure == ERROR_FILE_EXISTS) ? "exists" : "disk";
                }
                else {
                    impl->info.phase="complete"; impl->info.busy=false;
                    // The publishing checkpoint + FileId recover a crash at this exact point.
                    try { impl->Checkpoint(); } catch (...) {}
                    return {};
                }
            }
        }
    } catch (...) { error="disk"; }
    std::lock_guard lock{impl->mutex};
    impl->info.phase="paused"; impl->info.busy=false; impl->info.error=error;
    return error;
}
} // namespace Jadyx
