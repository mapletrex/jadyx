// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/network/http.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include <openssl/evp.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.Web.Http.Filters.h>
#include <winrt/Windows.Web.Http.Headers.h>
#include <winrt/Windows.Web.Http.h>

#include "common/logging.h"
#include "jadyx/network/mirror_download.h"
#include "jadyx/storage/atomic_file.h"

namespace Jadyx::Http {
namespace {
namespace fs = std::filesystem;
using namespace winrt::Windows::Web::Http;
using winrt::Windows::Foundation::AsyncStatus;
using winrt::Windows::Storage::Streams::Buffer;
using winrt::Windows::Storage::Streams::InputStreamOptions;

/// How long one step (the answer's headers, a piece of the body) may take before it counts as a
/// dropped connection. A download that stalls this long resumes on its next try.
constexpr auto Patience = std::chrono::seconds{20};
/// The same for one connection of several: another server can take over its piece.
constexpr auto MirrorPatience = std::chrono::seconds{6};

/// Waits for `operation`; false when it failed, the stop token fired or it took too long.
/// An operation takes one Completed handler only (wait_for sets one too, so it cannot be called
/// again): the handler is set once and the wait polls it for the stop token.
template <typename Operation>
bool Await(const Operation& operation, std::stop_token stop,
           std::chrono::seconds patience = Patience) {
    struct Signal {
        std::mutex mutex;
        std::condition_variable done_cv;
        bool done{};
    };
    const auto signal = std::make_shared<Signal>();
    operation.Completed([signal](auto&&, AsyncStatus) {
        {
            const std::scoped_lock lock{signal->mutex};
            signal->done = true;
        }
        signal->done_cv.notify_all();
    });
    const auto until = std::chrono::steady_clock::now() + patience;
    std::unique_lock lock{signal->mutex};
    while (!signal->done) {
        if (stop.stop_requested() || std::chrono::steady_clock::now() >= until) {
            lock.unlock();
            operation.Cancel();
            return false;
        }
        signal->done_cv.wait_for(lock, std::chrono::milliseconds{100});
    }
    return operation.Status() == AsyncStatus::Completed;
}

/// A client per call: they are cheap, and each lives and dies in the worker's apartment. The HTTP
/// stack keeps no cache of its own; what is worth keeping is kept here.
HttpClient MakeClient(bool updates = false) {
    Filters::HttpBaseProtocolFilter filter;
    if (updates)
        filter.AllowAutoRedirect(false);
    filter.CacheControl().ReadBehavior(Filters::HttpCacheReadBehavior::NoCache);
    filter.CacheControl().WriteBehavior(Filters::HttpCacheWriteBehavior::NoCache);
    HttpClient client{filter};
    client.DefaultRequestHeaders().UserAgent().TryParseAdd(L"Jadyx-mods/1.0");
    return client;
}

std::string Text(const fs::path& path) {
    const auto text = path.u8string();
    return {text.begin(), text.end()};
}

std::optional<std::string> Body(const HttpResponseMessage& response, std::size_t max_bytes,
                                std::stop_token stop) {
    if (const auto length = response.Content().Headers().ContentLength();
        length && length.Value() > max_bytes)
        return std::nullopt;
    const auto read = response.Content().ReadAsBufferAsync();
    if (!Await(read, stop))
        return std::nullopt;
    const auto buffer = read.GetResults();
    if (buffer.Length() > max_bytes)
        return std::nullopt;
    return std::string{reinterpret_cast<const char*>(buffer.data()), buffer.Length()};
}

std::mutex checked_mutex;
std::map<fs::path, std::chrono::steady_clock::time_point> checked;

class Md5 {
public:
    Md5() : context{EVP_MD_CTX_new(), EVP_MD_CTX_free} {
        Reset();
    }
    void Reset() {
        if (context)
            EVP_DigestInit_ex(context.get(), EVP_md5(), nullptr);
    }
    void Add(const void* data, std::size_t size) {
        if (context)
            EVP_DigestUpdate(context.get(), data, size);
    }
    std::string Hex() {
        unsigned char digest[EVP_MAX_MD_SIZE];
        unsigned int size = 0;
        if (!context || EVP_DigestFinal_ex(context.get(), digest, &size) != 1)
            return {};
        static constexpr char hex[] = "0123456789abcdef";
        std::string out;
        for (unsigned int i = 0; i < size; ++i) {
            out += hex[digest[i] >> 4];
            out += hex[digest[i] & 0xF];
        }
        return out;
    }

private:
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context;
};

/// Hashes what a resumed download already holds; false when stopped or unreadable.
bool HashFile(const fs::path& path, Md5& md5, std::stop_token stop) {
    std::ifstream in{path, std::ios::binary};
    if (!in)
        return false;
    std::vector<char> chunk(1u << 20);
    while (in) {
        if (stop.stop_requested())
            return false;
        in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        md5.Add(chunk.data(), static_cast<std::size_t>(in.gcount()));
    }
    return in.eof();
}

} // namespace

fs::path CacheFolder() {
    try {
        return fs::path{winrt::Windows::Storage::ApplicationData::Current()
                            .LocalCacheFolder()
                            .Path()
                            .c_str()} /
               L"mods";
    } catch (const winrt::hresult_error&) {
    }
    return {};
}

std::optional<std::string> Get(const std::string& url, std::stop_token stop,
                               std::size_t max_bytes) {
    try {
        auto client = MakeClient();
        const auto send = client.GetAsync(winrt::Windows::Foundation::Uri{winrt::to_hstring(url)},
                                          HttpCompletionOption::ResponseHeadersRead);
        if (!Await(send, stop)) {
            if (!stop.stop_requested())
                LOG_WARNING(Frontend, "Mods: {} timed out", url);
            return std::nullopt;
        }
        const auto response = send.GetResults();
        if (response.StatusCode() != HttpStatusCode::Ok) {
            LOG_WARNING(Frontend, "Mods: {} answered {}", url,
                        static_cast<int>(response.StatusCode()));
            return std::nullopt;
        }
        return Body(response, max_bytes, stop);
    } catch (const winrt::hresult_error& error) {
        LOG_WARNING(Frontend, "Mods: {} failed: {}", url, winrt::to_string(error.message()));
        return std::nullopt;
    }
}

std::optional<std::string> GetCached(const std::string& url, const fs::path& file,
                                     int recheck_minutes, std::stop_token stop) {
    auto etag_path = file;
    etag_path += ".etag";
    auto cached = ReadWholeFile(file);
    {
        const std::scoped_lock lock{checked_mutex};
        const auto found = checked.find(file);
        if (cached && found != checked.end() &&
            std::chrono::steady_clock::now() - found->second <
                std::chrono::minutes{recheck_minutes})
            return cached;
    }
    const auto mark = [&] {
        const std::scoped_lock lock{checked_mutex};
        checked[file] = std::chrono::steady_clock::now();
    };
    try {
        auto client = MakeClient();
        HttpRequestMessage request{HttpMethod::Get(),
                                   winrt::Windows::Foundation::Uri{winrt::to_hstring(url)}};
        if (const auto etag = ReadWholeFile(etag_path); cached && etag && !etag->empty())
            request.Headers().TryAppendWithoutValidation(L"If-None-Match",
                                                         winrt::to_hstring(*etag));
        const auto send =
            client.SendRequestAsync(request, HttpCompletionOption::ResponseHeadersRead);
        if (!Await(send, stop))
            return cached;
        const auto response = send.GetResults();
        if (response.StatusCode() == HttpStatusCode::NotModified && cached) {
            mark();
            return cached;
        }
        if (response.StatusCode() != HttpStatusCode::Ok) {
            LOG_WARNING(Frontend, "Mods: {} answered {}", url,
                        static_cast<int>(response.StatusCode()));
            return cached;
        }
        auto body = Body(response, 16u << 20, stop);
        if (!body)
            return cached;
        std::error_code ec;
        fs::create_directories(file.parent_path(), ec);
        WriteFileAtomically(file, *body);
        if (response.Headers().HasKey(L"ETag"))
            WriteFileAtomically(etag_path, winrt::to_string(response.Headers().Lookup(L"ETag")));
        mark();
        return body;
    } catch (const winrt::hresult_error& error) {
        LOG_WARNING(Frontend, "Mods: {} failed: {}", url, winrt::to_string(error.message()));
        return cached;
    }
}

DownloadError Download(const std::string& url, const fs::path& part, const std::string& md5,
                       std::uint64_t max_bytes, std::stop_token stop,
                       const DownloadProgress& progress, std::string& detail) {
    std::error_code ec;
    fs::create_directories(part.parent_path(), ec);
    const auto stopped = [&] {
        return stop.stop_requested() ? DownloadError::Cancelled : DownloadError::Network;
    };
    try {
        std::uint64_t have = fs::exists(part, ec) ? fs::file_size(part, ec) : 0;
        if (ec)
            have = 0;
        Md5 hash;
        if (have > 0 && !md5.empty() && !HashFile(part, hash, stop)) {
            if (stop.stop_requested())
                return DownloadError::Cancelled;
            fs::remove(part, ec);
            have = 0;
            hash.Reset();
        }
        auto client = MakeClient();
        HttpRequestMessage request{HttpMethod::Get(),
                                   winrt::Windows::Foundation::Uri{winrt::to_hstring(url)}};
        if (have > 0)
            request.Headers().TryAppendWithoutValidation(L"Range",
                                                         L"bytes=" + std::to_wstring(have) + L"-");
        const auto send =
            client.SendRequestAsync(request, HttpCompletionOption::ResponseHeadersRead);
        if (!Await(send, stop)) {
            detail = "no answer";
            return stopped();
        }
        const auto response = send.GetResults();
        const auto status = response.StatusCode();
        // A server that ignores Range sends the whole file again: start over.
        bool append = status == HttpStatusCode::PartialContent;
        if (status == HttpStatusCode::RequestedRangeNotSatisfiable && have > 0) {
            // Nothing past what is here: the file was complete when the page closed.
        } else if (status != HttpStatusCode::Ok && !append) {
            detail = "HTTP " + std::to_string(static_cast<int>(status));
            return DownloadError::Network;
        } else {
            if (!append) {
                have = 0;
                hash.Reset();
            }
            std::uint64_t total = 0;
            if (const auto length = response.Content().Headers().ContentLength())
                total = have + length.Value();
            if (total > max_bytes) {
                detail = std::to_string(total) + " bytes";
                fs::remove(part, ec);
                return DownloadError::TooLarge;
            }
            std::ofstream out{part, std::ios::binary | (append ? std::ios::app : std::ios::trunc)};
            if (!out) {
                detail = "cannot write " + Text(part);
                return DownloadError::Write;
            }
            const auto open = response.Content().ReadAsInputStreamAsync();
            if (!Await(open, stop))
                return stopped();
            const auto stream = open.GetResults();
            Buffer buffer{1u << 18};
            while (true) {
                const auto read =
                    stream.ReadAsync(buffer, buffer.Capacity(), InputStreamOptions::Partial);
                if (!Await(read, stop)) {
                    detail = "connection lost at " + std::to_string(have);
                    return stopped(); // What arrived is kept for the next try.
                }
                const auto chunk = read.GetResults();
                if (chunk.Length() == 0)
                    break;
                out.write(reinterpret_cast<const char*>(chunk.data()), chunk.Length());
                if (!out) {
                    detail = "cannot write " + Text(part);
                    return DownloadError::Write;
                }
                hash.Add(chunk.data(), chunk.Length());
                have += chunk.Length();
                if (have > max_bytes) {
                    out.close();
                    fs::remove(part, ec);
                    return DownloadError::TooLarge;
                }
                if (progress)
                    progress(have, std::max(total, have));
            }
            out.close();
            if (total > 0 && have < total) {
                detail = "ended at " + std::to_string(have) + " of " + std::to_string(total);
                return DownloadError::Network;
            }
        }
        if (!md5.empty()) {
            const auto got = hash.Hex();
            if (got != md5) {
                detail = "md5 " + got + " instead of " + md5;
                fs::remove(part, ec);
                return DownloadError::Checksum;
            }
        }
        return DownloadError::None;
    } catch (const winrt::hresult_error& error) {
        detail = winrt::to_string(error.message());
        return stopped();
    }
}

namespace {
/// The body of a range answer. Reads what has arrived, like Download.
class WebRangeStream final : public RangeStream {
public:
    WebRangeStream(HttpResponseMessage response_, winrt::Windows::Storage::Streams::IInputStream stream_,
                   std::uint64_t left_)
        : response{std::move(response_)}, stream{std::move(stream_)}, left{left_} {}
    ~WebRangeStream() override {
        try {
            // Read to its end, the connection stays open for the next request; else this drops it.
            stream.Close();
            response.Close();
        } catch (const winrt::hresult_error&) {
        }
    }
    std::int64_t Read(char* out, std::size_t size, std::stop_token stop) override {
        try {
            const auto wanted = static_cast<std::uint32_t>(std::min<std::size_t>(size, buffer.Capacity()));
            const auto read = stream.ReadAsync(buffer, wanted, InputStreamOptions::Partial);
            if (!Await(read, stop, MirrorPatience)) return -1;
            const auto chunk = read.GetResults();
            const auto length = std::min(chunk.Length(), wanted);
            std::memcpy(out, chunk.data(), length);
            left -= std::min<std::uint64_t>(left, length);
            if (length > 0 && left == 0) SeeEnd(stop);
            return length;
        } catch (const winrt::hresult_error&) {
            return -1;
        }
    }

private:
    /// All of it is here; reading the end as well is what frees the connection for another request.
    void SeeEnd(std::stop_token stop) {
        try {
            Await(stream.ReadAsync(buffer, 1, InputStreamOptions::Partial), stop, std::chrono::seconds{1});
        } catch (const winrt::hresult_error&) {
        }
    }

    HttpResponseMessage response;
    winrt::Windows::Storage::Streams::IInputStream stream;
    std::uint64_t left; ///< Bytes of the body still to come.
    Buffer buffer{256u << 10};
};

/// "Range: bytes=first-last", and the answer once its headers are here; null without one.
HttpResponseMessage SendRange(const HttpClient& client, const std::string& url, std::uint64_t first,
                              std::uint64_t last, std::stop_token stop, std::chrono::seconds patience) {
    HttpRequestMessage request{HttpMethod::Get(), winrt::Windows::Foundation::Uri{winrt::to_hstring(url)}};
    request.Headers().TryAppendWithoutValidation(
        L"Range", L"bytes=" + std::to_wstring(first) + L"-" + std::to_wstring(last));
    const auto send = client.SendRequestAsync(request, HttpCompletionOption::ResponseHeadersRead);
    return Await(send, stop, patience) ? send.GetResults() : HttpResponseMessage{nullptr};
}

/// Whether a 206 says which bytes of how many it holds.
bool ReadContentRange(const HttpResponseMessage& response, std::uint64_t& first, std::uint64_t& total) {
    const auto range = response.Content().Headers().ContentRange();
    if (!range || !range.FirstBytePosition() || !range.Length()) return false;
    first = range.FirstBytePosition().Value();
    total = range.Length().Value();
    return true;
}

/// The file's URLs on every server, from where the site sends a download of `url`. The server it
/// picked is not asked anything: it may be the slow one, or not answer at all. Empty when that is
/// not a known server; null without an answer.
std::optional<std::vector<std::string>> FindMirrors(const std::string& url, std::uint64_t have,
                                                    const MirrorUrls& mirrors, std::stop_token stop) {
    try {
        const auto client = MakeClient(true); // Redirects are read, not followed.
        std::string at = url;
        for (int hop = 0; hop < 5; ++hop) {
            // A range, for when it is the file itself that answers.
            const auto response = SendRange(client, at, have, have, stop, Patience / 2);
            if (!response) return std::nullopt;
            const int status = static_cast<int>(response.StatusCode());
            const auto location = status >= 300 && status < 400 ? response.Headers().Location() : nullptr;
            response.Close();
            if (!location) return status == 206 ? mirrors(at) : std::vector<std::string>{};
            const winrt::Windows::Foundation::Uri base{winrt::to_hstring(at)};
            at = winrt::to_string(base.CombineUri(location.RawUri()).AbsoluteUri());
            if (auto urls = mirrors(at); !urls.empty()) return urls;
        }
    } catch (const winrt::hresult_error&) {
        return std::nullopt;
    }
    return std::vector<std::string>{};
}

/// One client for as long as the connection is needed: it reuses what is open to the same server.
class WebRangeConnection final : public RangeConnection {
public:
    WebRangeConnection() {
        filter.AllowAutoRedirect(false); // These URLs name their server already.
        filter.AllowUI(false);
        filter.CacheControl().ReadBehavior(Filters::HttpCacheReadBehavior::NoCache);
        filter.CacheControl().WriteBehavior(Filters::HttpCacheWriteBehavior::NoCache);
        // HTTP/2 would put the pieces of one server on one connection.
        filter.MaxVersion(HttpVersion::Http11);
        client = HttpClient{filter};
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(L"Jadyx-mods/1.0");
    }

    RangeAnswer Open(const std::string& url, std::uint64_t first, std::uint64_t last,
                     std::stop_token stop) override {
        RangeAnswer answer;
        try {
            const auto response = SendRange(client, url, first, last, stop, MirrorPatience);
            if (!response) return answer;
            if (response.StatusCode() == HttpStatusCode::PartialContent &&
                ReadContentRange(response, answer.first, answer.total)) {
                const auto open = response.Content().ReadAsInputStreamAsync();
                if (!Await(open, stop, MirrorPatience)) return {};
                answer.stream = std::make_unique<WebRangeStream>(response, open.GetResults(), last - first + 1);
            }
            answer.status = static_cast<int>(response.StatusCode());
        } catch (const winrt::hresult_error&) {
            return {};
        }
        return answer;
    }

private:
    Filters::HttpBaseProtocolFilter filter;
    HttpClient client{nullptr};
};

class WebRangeTransport final : public RangeTransport {
public:
    std::unique_ptr<RangeConnection> Connect() override { return std::make_unique<WebRangeConnection>(); }
    void EnterThread() override { winrt::init_apartment(winrt::apartment_type::multi_threaded); }
    void LeaveThread() override { winrt::uninit_apartment(); }
};
} // namespace

std::optional<DownloadError> DownloadMirrored(const std::string& url, const fs::path& part,
                                              const std::string& md5, std::uint64_t size,
                                              const MirrorUrls& mirrors, std::stop_token stop,
                                              const DownloadProgress& progress, std::string& detail,
                                              MirrorReport& report) {
    if (md5.empty() || size == 0 || !mirrors) return std::nullopt;
    std::error_code ec;
    fs::create_directories(part.parent_path(), ec);
    std::uint64_t have = fs::exists(part, ec) ? fs::file_size(part, ec) : 0;
    if (ec || have >= size) return std::nullopt;
    const auto began = have;
    auto found = FindMirrors(url, have, mirrors, stop);
    if (stop.stop_requested()) return DownloadError::Cancelled;
    if (!found) {
        detail = "no answer from the site";
        return DownloadError::Network;
    }
    const auto urls = std::move(*found);
    if (urls.empty()) return std::nullopt;

    Md5 hash;
    if (have > 0 && !HashFile(part, hash, stop))
        return stop.stop_requested() ? std::optional{DownloadError::Cancelled} : std::nullopt;
    std::ofstream out{part, std::ios::binary | (have > 0 ? std::ios::app : std::ios::trunc)};
    if (!out) {
        detail = "cannot write " + Text(part);
        return DownloadError::Write;
    }
    const auto sink = [&](const char* data, std::size_t length) {
        if (!out.write(data, static_cast<std::streamsize>(length))) return false;
        hash.Add(data, length);
        have += length;
        return true;
    };
    // Going on with one connection starts from what is on disk: what was shown does not go back.
    std::uint64_t shown = have;
    const auto arrived = [&](std::uint64_t done) {
        shown = std::max(shown, done);
        if (progress) progress(shown, size);
    };
    WebRangeTransport transport;
    auto result = DownloadFromMirrors(transport, urls, have, size, sink, stop, arrived, report);
    if (result == MirrorResult::Busy) {
        // Asked for fewer requests: one connection, to the server that did best so far.
        MirrorOptions single;
        single.connections = 1;
        const auto best = std::vector<std::string>{report.best.empty() ? urls.front() : report.best};
        result = DownloadFromMirrors(transport, best, have, size, sink, stop, arrived, report, single);
    }
    out.close();
    switch (result) {
    case MirrorResult::Done: break;
    case MirrorResult::Cancelled: return DownloadError::Cancelled;
    case MirrorResult::Write: detail = "cannot write " + Text(part); return DownloadError::Write;
    case MirrorResult::Busy:
    case MirrorResult::Network:
        if (have == began) return std::nullopt; // None has it, or gives parts of it.
        detail = "servers gave up at " + std::to_string(have);
        return DownloadError::Network;
    }
    if (!out) {
        detail = "cannot write " + Text(part);
        return DownloadError::Write;
    }
    if (const auto got = hash.Hex(); got != md5) {
        detail = "md5 " + got + " instead of " + md5;
        fs::remove(part, ec);
        return DownloadError::Checksum;
    }
    return DownloadError::None;
}

namespace {
bool WriteUpdateSidecar(const fs::path& path, std::string_view body) {
    auto temporary = path;
    temporary += L".new";
    {
        std::ofstream output{temporary, std::ios::binary | std::ios::trunc};
        if (!output ||
            !output.write(body.data(), static_cast<std::streamsize>(body.size())).flush())
            return false;
    }
    std::error_code ec;
    fs::rename(temporary, path, ec);
    const bool saved = !ec;
    if (!saved)
        fs::remove(temporary, ec);
    return saved;
}
} // namespace

namespace {
HttpResponseMessage SendUpdateRequest(const HttpClient& client, const HttpRequestMessage& request,
                                      std::stop_token stop) {
    using winrt::Windows::Foundation::Uri;
    const auto initial = request.RequestUri();
    auto uri = initial;
    const auto github = [](const winrt::hstring& host) {
        return host == L"github.com" || host == L"api.github.com" ||
               host == L"release-assets.githubusercontent.com" ||
               host == L"objects.githubusercontent.com";
    };
    std::vector<std::pair<winrt::hstring, winrt::hstring>> headers;
    for (const auto& header : request.Headers())
        headers.emplace_back(header.Key(), header.Value());
    for (unsigned hop = 0; hop < 6; ++hop) {
        HttpRequestMessage next{HttpMethod::Get(), uri};
        for (const auto& [key, value] : headers)
            next.Headers().TryAppendWithoutValidation(key, value);
        const auto send = client.SendRequestAsync(next, HttpCompletionOption::ResponseHeadersRead);
        if (!Await(send, stop))
            return nullptr;
        auto response = send.GetResults();
        const auto status = static_cast<unsigned>(response.StatusCode());
        if (status != 301 && status != 302 && status != 303 && status != 307 && status != 308)
            return response;
        const auto location = response.Headers().Location();
        if (!location)
            return nullptr;
        const auto redirected = uri.CombineUri(location.RawUri());
        // No HTTPS downgrade and no redirection to an unrelated origin. Loopback HTTP is used
        // only by the transport harness; production URLs are pinned HTTPS GitHub asset URLs.
        if (redirected.SchemeName() != initial.SchemeName() || !redirected.UserName().empty() ||
            !redirected.Password().empty() ||
            (github(initial.Host())
                 ? !github(redirected.Host())
                 : redirected.Host() != initial.Host() || redirected.Port() != initial.Port()))
            return nullptr;
        response.Close();
        uri = redirected;
    }
    return nullptr;
}
} // namespace

Response Fetch(const std::string& url, const std::string& etag, std::stop_token stop,
               std::size_t max_bytes) {
    try {
        auto client = MakeClient(true);
        HttpRequestMessage request{HttpMethod::Get(),
                                   winrt::Windows::Foundation::Uri{winrt::to_hstring(url)}};
        if (!etag.empty())
            request.Headers().TryAppendWithoutValidation(L"If-None-Match", winrt::to_hstring(etag));
        const auto response = SendUpdateRequest(client, request, stop);
        if (!response)
            return {};
        Response result{static_cast<unsigned>(response.StatusCode())};
        if (response.Headers().HasKey(L"ETag"))
            result.etag = winrt::to_string(response.Headers().Lookup(L"ETag"));
        if (result.status == 200) {
            // Bound the stream itself: ReadAsBufferAsync could allocate an unbounded chunked body.
            auto open = response.Content().ReadAsInputStreamAsync();
            if (!Await(open, stop))
                return {};
            auto stream = open.GetResults();
            Buffer buffer{64u << 10};
            for (;;) {
                auto read =
                    stream.ReadAsync(buffer, buffer.Capacity(), InputStreamOptions::Partial);
                if (!Await(read, stop))
                    return {};
                auto chunk = read.GetResults();
                if (!chunk.Length())
                    break;
                if (chunk.Length() > max_bytes - result.body.size())
                    return {};
                result.body.append(reinterpret_cast<const char*>(chunk.data()), chunk.Length());
            }
        }
        return result;
    } catch (...) {
        return {};
    }
}

DownloadError DownloadVerified(const std::string& url, const fs::path& part,
                               const std::string& sha256, std::uint64_t bytes, std::stop_token stop,
                               const DownloadProgress& progress,
                               const std::function<void()>& verifying) {
    std::error_code ec;
    fs::create_directories(part.parent_path(), ec);
    const auto validator = fs::path{part.wstring() + L".validator"};
    const auto identity = fs::path{part.wstring() + L".identity"};
    const auto binding = url + "\n" + sha256 + "\n" + std::to_string(bytes);
    auto have = fs::exists(part, ec) ? fs::file_size(part, ec) : 0;
    if (ec || have > bytes || ReadWholeFile(identity).value_or("") != binding) {
        fs::remove(part, ec);
        fs::remove(validator, ec);
        have = 0;
    }
    if (!WriteUpdateSidecar(identity, binding))
        return DownloadError::Write;
    try {
        if (have != bytes) {
            auto client = MakeClient(true);
            HttpRequestMessage request{HttpMethod::Get(),
                                       winrt::Windows::Foundation::Uri{winrt::to_hstring(url)}};
            const auto old = ReadWholeFile(validator).value_or("");
            // A partial file without a strong resource validator cannot safely be appended.
            if (have && !old.empty()) {
                request.Headers().TryAppendWithoutValidation(
                    L"Range", L"bytes=" + std::to_wstring(have) + L"-");
                request.Headers().TryAppendWithoutValidation(L"If-Range", winrt::to_hstring(old));
            } else
                have = 0;
            const auto response = SendUpdateRequest(client, request, stop);
            if (!response)
                return stop.stop_requested() ? DownloadError::Cancelled : DownloadError::Network;
            std::string next;
            if (response.Headers().HasKey(L"ETag"))
                next = winrt::to_string(response.Headers().Lookup(L"ETag"));
            if (next.starts_with("W/"))
                next.clear();
            if (response.StatusCode() == HttpStatusCode::PartialContent) {
                const auto range = response.Content().Headers().ContentRange();
                if (!have || old.empty() || next != old || !range || !range.FirstBytePosition() ||
                    !range.LastBytePosition() || !range.Length() ||
                    range.FirstBytePosition().Value() != have ||
                    range.LastBytePosition().Value() != bytes - 1 ||
                    range.Length().Value() != bytes)
                    return DownloadError::Network;
            } else if (response.StatusCode() == HttpStatusCode::Ok)
                have = 0;
            else
                return DownloadError::Network;
            if (const auto len = response.Content().Headers().ContentLength();
                len && len.Value() != bytes - have)
                return DownloadError::Checksum;
            const auto space = fs::space(part.parent_path(), ec);
            if (ec || space.available < bytes - have + (16u << 20))
                return DownloadError::Write;
            if (!WriteUpdateSidecar(validator, next))
                return DownloadError::Write;
            std::ofstream output{part, std::ios::binary | (have ? std::ios::app : std::ios::trunc)};
            if (!output)
                return DownloadError::Write;
            auto open = response.Content().ReadAsInputStreamAsync();
            if (!Await(open, stop))
                return DownloadError::Network;
            auto stream = open.GetResults();
            Buffer buffer{256u << 10};
            for (;;) {
                if (stop.stop_requested())
                    return DownloadError::Cancelled;
                auto read =
                    stream.ReadAsync(buffer, buffer.Capacity(), InputStreamOptions::Partial);
                if (!Await(read, stop))
                    return stop.stop_requested() ? DownloadError::Cancelled
                                                 : DownloadError::Network;
                auto chunk = read.GetResults();
                if (!chunk.Length())
                    break;
                if (chunk.Length() > bytes - have)
                    return DownloadError::Checksum;
                if (!output.write(reinterpret_cast<const char*>(chunk.data()), chunk.Length())
                         .flush())
                    return DownloadError::Write;
                have += chunk.Length();
                if (progress)
                    progress(have, bytes);
            }
            if (have != bytes)
                return DownloadError::Network;
        }
        if (verifying)
            verifying();
        std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> hash{EVP_MD_CTX_new(),
                                                                     EVP_MD_CTX_free};
        if (!hash || EVP_DigestInit_ex(hash.get(), EVP_sha256(), nullptr) != 1)
            return DownloadError::Checksum;
        std::ifstream input{part, std::ios::binary};
        std::array<char, 65536> buffer{};
        if (!input)
            return DownloadError::Write;
        while (input) {
            if (stop.stop_requested())
                return DownloadError::Cancelled;
            input.read(buffer.data(), buffer.size());
            if (EVP_DigestUpdate(hash.get(), buffer.data(),
                                 static_cast<std::size_t>(input.gcount())) != 1)
                return DownloadError::Checksum;
        }
        if (!input.eof())
            return DownloadError::Write;
        input.close(); // Windows cannot remove a corrupt file while this read handle is open.
        unsigned char digest[EVP_MAX_MD_SIZE];
        unsigned size{};
        if (EVP_DigestFinal_ex(hash.get(), digest, &size) != 1)
            return DownloadError::Checksum;
        std::string hex;
        constexpr char digits[] = "0123456789abcdef";
        for (unsigned n = 0; n < size; ++n) {
            hex += digits[digest[n] >> 4];
            hex += digits[digest[n] & 15];
        }
        if (hex != sha256) {
            fs::remove(part, ec);
            fs::remove(validator, ec);
            return DownloadError::Checksum;
        }
        return DownloadError::None;
    } catch (...) {
        return stop.stop_requested() ? DownloadError::Cancelled : DownloadError::Network;
    }
}

ApiResponse Send(const ApiRequest& request, std::stop_token stop) {
    using winrt::Windows::Foundation::Uri;
    if (!request.url.starts_with("https://") ||
        (request.method != "GET" && request.method != "POST"))
        return {};
    try {
        Filters::HttpBaseProtocolFilter filter;
        filter.AllowAutoRedirect(false);
        filter.AllowUI(false);
        filter.CookieUsageBehavior(Filters::HttpCookieUsageBehavior::NoCookies);
        filter.CacheControl().ReadBehavior(Filters::HttpCacheReadBehavior::NoCache);
        filter.CacheControl().WriteBehavior(Filters::HttpCacheWriteBehavior::NoCache);
        HttpClient client{filter};
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(L"Jadyx/1.0");

        HttpRequestMessage message{request.method == "POST" ? HttpMethod::Post() : HttpMethod::Get(),
                                   Uri{winrt::to_hstring(request.url)}};
        message.Headers().Accept().TryParseAdd(winrt::to_hstring(request.accept));
        for (const auto& [name, value] : request.headers)
            message.Headers().TryAppendWithoutValidation(winrt::to_hstring(name),
                                                         winrt::to_hstring(value));
        if (!request.bearer.empty())
            message.Headers().Authorization(Headers::HttpCredentialsHeaderValue{
                L"Bearer", winrt::to_hstring(request.bearer)});
        if (request.method == "POST") {
            HttpStringContent content{winrt::to_hstring(request.body),
                                      winrt::Windows::Storage::Streams::UnicodeEncoding::Utf8};
            if (!request.content_type.empty())
                content.Headers().ContentType(Headers::HttpMediaTypeHeaderValue{
                    winrt::to_hstring(request.content_type)});
            message.Content(content);
        }
        const auto send = client.SendRequestAsync(message, HttpCompletionOption::ResponseHeadersRead);
        if (!Await(send, stop))
            return {};
        const auto response = send.GetResults();
        ApiResponse result;
        if (response.Headers().HasKey(L"Retry-After"))
            result.retry_after = winrt::to_string(response.Headers().Lookup(L"Retry-After"));
        auto body = Body(response, request.max_bytes, stop);
        if (!body)
            return {};
        result.status = static_cast<unsigned>(response.StatusCode());
        result.body = std::move(*body);
        return result;
    } catch (...) {
        return {};
    }
}

} // namespace Jadyx::Http
