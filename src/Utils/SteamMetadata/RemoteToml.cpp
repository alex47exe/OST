#include "RemoteToml.h"
#include "OSTPlatform/include/Http.h"
#include "Utils/Config/Config.h"
#include "Utils/Logging/Log.h"
#include "Utils/SteamMetadata/SteamDiagnostics.h"
#include "Utils/ProjectInfo.h"

#include <algorithm>
#include <windows.h>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace RemoteToml {

namespace {
    // Metadata source layout: the `pattern` and `ipc` branches of ProjectInfo::kRepoUrl,
    // laid out as {component}/{sha256}.toml, with a maintained fork and the original
    // tracker as fallbacks. See ProjectInfo.h.

    static bool HasPlaceholder(std::string_view text, std::string_view placeholder)
    {
        return text.find(placeholder) != std::string_view::npos;
    }

    static bool IsValidTemplate(std::string_view urlTemplate)
    {
        return HasPlaceholder(urlTemplate, "{channel}") &&
               HasPlaceholder(urlTemplate, "{component}") &&
               HasPlaceholder(urlTemplate, "{sha256}");
    }

    static void ReplaceAll(std::string& text,
                           std::string_view from,
                           std::string_view to)
    {
        size_t pos = 0;
        while ((pos = text.find(from, pos)) != std::string::npos) {
            text.replace(pos, from.size(), to);
            pos += to.size();
        }
    }

    static std::string ExpandTemplate(std::string urlTemplate,
                                      const Request& request,
                                      std::string_view sha256)
    {
        ReplaceAll(urlTemplate, "{channel}", request.channel);
        ReplaceAll(urlTemplate, "{component}", request.component);
        ReplaceAll(urlTemplate, "{sha256}", sha256);
        return urlTemplate;
    }

    // A request with a hard upper bound.
    // WinHTTP's own timeout only covers the "waiting for data" step: when the server accepts the
    // connection but never starts responding, the call hangs forever. Usually harmless, but this
    // code runs while hooks are being installed, and one hang pins the whole startup sequence so
    // the user has to kill Steam from Task Manager. So the request runs on its own thread and the
    // main thread gives up on time, leaving the caller to take the failure branch.
    static OSTPlatform::Http::Result ExecuteWithDeadline(const char* url,
                                                          uint32_t budgetMs) {
        struct State {
            std::mutex mutex;
            std::condition_variable cv;
            bool done = false;
            OSTPlatform::Http::Result result;
        };

        // Shared state instead of a stack object: the worker may still be running after a timeout.
        auto state = std::make_shared<State>();
        const std::string urlCopy = url ? url : "";

        std::thread worker([state, urlCopy] {
            auto r = OSTPlatform::Http::Execute(L"GET", urlCopy.c_str(),
                                                nullptr, 0, nullptr);
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                state->result = std::move(r);
                state->done = true;
            }
            state->cv.notify_all();
        });

        {
            std::unique_lock<std::mutex> lock(state->mutex);
            if (state->cv.wait_for(lock, std::chrono::milliseconds(budgetMs),
                                   [&] { return state->done; })) {
                lock.unlock();
                worker.join();
                return state->result;
            }
        }

        LOG_WARN("RemoteToml: request exceeded {}ms deadline, abandoning URL {}",
                 budgetMs, urlCopy);
        // The underlying call is still stuck in there and cannot be terminated safely, so let it exit on its own.
        worker.detach();
        return OSTPlatform::Http::Result{};
    }

    // On some machines WinHTTP needs several seconds just to establish the connection, while the
    // same link through the system curl takes one or two hundred milliseconds — the difference is
    // in connection setup, not in the network itself. curl runs in its own process and does not
    // compete with Steam's own network initialization, so it serves as the fallback.
    static bool FetchWithCurl(const std::string& url,
                              const std::filesystem::path& outPath,
                              std::string& body) {
        namespace fs = std::filesystem;
        std::error_code ec;
        fs::remove(outPath, ec);

        auto toWide = [](const std::string& s) {
            if (s.empty()) return std::wstring();
            const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(),
                                              static_cast<int>(s.size()), nullptr, 0);
            if (n <= 0) return std::wstring();
            std::wstring w(static_cast<size_t>(n), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()),
                                w.data(), n);
            return w;
        };

        // Clean teardown: remove this temporary file on success and failure alike, so the cache
        // directory does not fill up with useless .curl copies.
        // Store the value, not a reference: the guard lives until the end of the function, and a
        // reference would tie its lifetime to the parameter's.
        struct Cleanup {
            std::filesystem::path path;
            ~Cleanup() {
                std::error_code cleanupEc;
                std::filesystem::remove(path, cleanupEc);
            }
        } cleanup{outPath};

        // Use an absolute path: do not depend on System32 being in PATH, and do not risk a same-named
        // curl being resolved first. The program ships with Windows 10 1803 and later; when it is
        // missing, treat the fallback as unavailable.
        wchar_t sysDir[MAX_PATH] = {};
        const UINT sysLen = GetSystemDirectoryW(sysDir, MAX_PATH);
        if (sysLen == 0 || sysLen >= MAX_PATH) {
            LOG_WARN("RemoteToml: GetSystemDirectoryW failed (error={})", GetLastError());
            return false;
        }
        std::wstring curlExe(sysDir, sysLen);
        curlExe += L"\\curl.exe";
        if (GetFileAttributesW(curlExe.c_str()) == INVALID_FILE_ATTRIBUTES) {
            LOG_WARN("RemoteToml: curl.exe not present in system directory, fallback unavailable");
            return false;
        }

        // --max-time sits below the outer wait limit so curl times out and exits on its own; only a
        // process that is truly stuck reaches the 12-second step and needs to be killed.
        std::wstring cmd = L"\"" + curlExe + L"\" -sS -L --max-time 10 -o \"";
        cmd += toWide(outPath.string());
        cmd += L"\" \"";
        cmd += toWide(url);
        cmd += L"\"";

        std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
        cmdBuf.push_back(L'\0');

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
                            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            LOG_WARN("RemoteToml: curl fallback failed to start (error={})", GetLastError());
            return false;
        }

        // A little more than curl's own --max-time is enough; going past it means the process is stuck.
        if (WaitForSingleObject(pi.hProcess, 12000) != WAIT_OBJECT_0) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 2000);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            LOG_WARN("RemoteToml: curl fallback timed out {}", url);
            return false;
        }

        DWORD exitCode = 1;
        GetExitCodeProcess(pi.hProcess, &exitCode);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);

        if (exitCode != 0) {
            LOG_WARN("RemoteToml: curl fallback exited {} ({})", exitCode, url);
            return false;
        }

        {
            std::ifstream ifs(outPath, std::ios::binary);
            if (ifs) {
                body.assign((std::istreambuf_iterator<char>(ifs)),
                            std::istreambuf_iterator<char>());
            }
        }   // Let the stream destruct first: Windows cannot delete a file that is still open
        fs::remove(outPath, ec);
        if (body.empty()) {
            LOG_WARN("RemoteToml: curl fallback produced empty body ({})", url);
            return false;
        }
        return true;
    }

    static std::vector<std::string> BuildUrlTemplates()
    {
        const std::string remoteUrlTemplate = Config::GetRemoteUrlTemplate();
        if (!remoteUrlTemplate.empty()) {
            if (!IsValidTemplate(remoteUrlTemplate)) {
                LOG_WARN("RemoteToml: remote.url_template must contain "
                         "{channel}, {component}, and {sha256}; remote fetch disabled");
                return {};
            }

            return { remoteUrlTemplate };
        }

        // Built-in order: this repository's metadata branches first (gh-proxy or raw
        // depending on [remote] order), then the jsDelivr mirror, the maintained fork,
        // and the original tracker as the last resort.
        std::vector<std::string> urls;
        if (Config::GetRemoteOrder() == "github-first") {
            urls.push_back(ProjectInfo::kLocalRawTemplate);
            urls.push_back(ProjectInfo::kLocalGhProxyTemplate);
        } else {
            urls.push_back(ProjectInfo::kLocalGhProxyTemplate);
            urls.push_back(ProjectInfo::kLocalRawTemplate);
        }
        urls.push_back(ProjectInfo::kLocalJsdelivrTemplate);
        urls.push_back(ProjectInfo::kForkRawTemplate);
        urls.push_back(ProjectInfo::kUpstreamRawTemplate);
        return urls;
    }

    static std::filesystem::path CacheDirFor(const Request& request)
    {
        const std::filesystem::path root = request.cacheRoot.empty()
            ? std::filesystem::path(request.dllPath).parent_path()
            : std::filesystem::path(request.cacheRoot);
        return root / "opensteamtool" / request.channel / request.component;
    }
} // namespace

Result Fetch(const Request& request)
{
    namespace fs = std::filesystem;
    Result out;

    // 1. SHA-256 of the DLL.
    const auto hashStart = std::chrono::steady_clock::now();
    out.sha256 = SteamDiagnostics::Sha256Of(request.dllPath);
    const auto hashMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - hashStart).count();

    if (out.sha256.empty()) {
        LOG_WARN("RemoteToml({}/{}): Sha256OfFile failed for {} ({} ms)",
                 request.channel, request.component, request.dllPath, hashMs);
        return out;
    }
    LOG_INFO("RemoteToml({}/{}): sha256 = {} ({} ms)",
             request.channel, request.component, out.sha256, hashMs);

    // 2. Cache path & dir.
    fs::path cacheDir  = CacheDirFor(request);
    fs::path cachePath = cacheDir / (out.sha256 + ".toml");
    const std::string cachePathText = cachePath.string();

    std::error_code mkdirEc;
    fs::create_directories(cacheDir, mkdirEc);
    if (mkdirEc) {
        LOG_WARN("RemoteToml({}/{}): could not create cache dir {} ({})",
                 request.channel, request.component, cacheDir.string(), mkdirEc.message());
    }

    // Cache first: pattern/IPC files are named by DLL SHA-256 and their content is immutable; a hit returns immediately,
    // so remote timeouts cannot block hook installation.
    // Exception: locally derived entries ("# Auto-derived ...") are re-checked against the mirrors so an upstream
    // publication replaces them; they still serve as the fallback when every mirror is unavailable.
    std::string derivedCacheBody;
    {
        std::error_code ec;
        if (fs::exists(cachePath, ec) && !ec) {
            const auto sz = fs::file_size(cachePath, ec);
            if (!ec && sz > 0) {
                std::ifstream ifs(cachePath, std::ios::binary);
                if (ifs) {
                    std::string buf((std::istreambuf_iterator<char>(ifs)),
                                     std::istreambuf_iterator<char>());
                    if (!buf.empty()) {
                        if (buf.rfind("# Auto-derived", 0) == 0) {
                            LOG_INFO("RemoteToml({}/{}): found locally derived cache {}; checking mirrors for a published copy",
                                     request.channel, request.component, cachePathText);
                            derivedCacheBody = std::move(buf);
                        } else {
                            LOG_INFO("RemoteToml({}/{}): loaded from cache {}",
                                     request.channel, request.component, cachePathText);
                            out.body = std::move(buf);
                            out.ok = true;
                            out.fromCache = true;
                            return out;
                        }
                    }
                }
                if (derivedCacheBody.empty()) {
                    LOG_WARN("RemoteToml({}/{}): cache file exists but failed to read or empty: {}",
                             request.channel, request.component, cachePathText);
                }
            }
        }
    }

    // 3. Cache miss -> try remote (poll all mirrors in order).
    // Try every mirror before declaring failure: CDN sync is delayed, so when the first mirror 404s the next may already have the file.
    // On a transport failure (non-404) each mirror is hit once more: cross-border links jitter often, and one retry absorbs the jitter;
    // 404 is not retried (refetching finds nothing either). Capped at one retry, so we do not burn time on the startup path.
    const std::vector<std::string> urlTemplates = BuildUrlTemplates();
    OSTPlatform::Http::Result http;
    std::string lastUrl;
    size_t notFoundCount = 0;

    for (size_t i = 0; i < urlTemplates.size(); ++i) {
        lastUrl = ExpandTemplate(urlTemplates[i], request, out.sha256);
        LOG_INFO("RemoteToml({}/{}): downloading {}",
                 request.channel, request.component, lastUrl);

        // A single request is capped at 5 seconds: the startup path cannot afford long waits, so a
        // stall moves on to the next mirror.
        constexpr uint32_t kRequestBudgetMs = 5000;
        http = ExecuteWithDeadline(lastUrl.c_str(), kRequestBudgetMs);

        if (http.ok && http.status == 200 && !http.body.empty()) break;

        // On these machines WinHTTP needs several seconds just to connect, while the same link through
        // the system curl takes one or two hundred milliseconds. So inside each mirror WinHTTP goes
        // first and, when it brings nothing back, curl follows immediately; only then does the next
        // mirror get a turn. A 404 means upstream really has no such file, so retrying another way is
        // pointless and the loop skips straight to the next mirror.
        if (!(http.ok && http.status == 404)) {
            const fs::path tmpOut = cachePath.string() + ".curl";
            std::string body;
            LOG_INFO("RemoteToml({}/{}): trying curl fallback {}",
                     request.channel, request.component, lastUrl);
            if (FetchWithCurl(lastUrl, tmpOut, body)) {
                std::error_code writeEc;
                {
                    std::ofstream ofs(cachePath, std::ios::binary | std::ios::trunc);
                    if (ofs) {
                        ofs.write(body.data(), static_cast<std::streamsize>(body.size()));
                        ofs.close();
                    }
                    if (!ofs) writeEc = std::make_error_code(std::errc::io_error);
                }
                if (writeEc) {
                    LOG_WARN("RemoteToml({}/{}): curl fallback could not write cache {}",
                             request.channel, request.component, cachePathText);
                } else {
                    LOG_INFO("RemoteToml({}/{}): cached to {} (curl)",
                             request.channel, request.component, cachePathText);
                }
                out.body = std::move(body);
                out.ok = true;
                return out;
            }
        }

        const bool hasNext = (i + 1 < urlTemplates.size());
        if (http.ok && http.status == 200) {
            LOG_WARN("RemoteToml({}/{}): mirror returned empty body: {}{}",
                     request.channel, request.component, lastUrl,
                     hasNext ? ", trying next mirror" : "");
        } else if (http.ok && http.status == 404) {
            ++notFoundCount;
            LOG_WARN("RemoteToml({}/{}): mirror has no such file (HTTP 404): {}{}",
                     request.channel, request.component, lastUrl,
                     hasNext ? ", trying next mirror" : "");
        } else if (hasNext) {
            LOG_WARN("RemoteToml({}/{}): mirror failed ({} ok={} HTTP={}), falling back",
                     request.channel, request.component, lastUrl, http.ok, http.status);
        }
    }

    // 4. Remote OK → write cache, return body.
    if (http.ok && http.status == 200 && !http.body.empty()) {
        // Write a temporary file first, then replace, so a crash cannot leave the cache file truncated
        fs::path tmpPath = cachePath;
        tmpPath += ".tmp";
        std::error_code writeEc;
        {
            std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
            if (ofs) {
                ofs.write(http.body.data(),
                          static_cast<std::streamsize>(http.body.size()));
                ofs.close();
            }
            if (!ofs)
                writeEc = std::make_error_code(std::errc::io_error);
        }
        if (!writeEc) {
            fs::remove(cachePath, writeEc);
            if (!writeEc)
                fs::rename(tmpPath, cachePath, writeEc);
        }
        if (writeEc) {
            LOG_WARN("RemoteToml({}/{}): could not write cache {} ({})",
                     request.channel, request.component, cachePathText, writeEc.message());
            std::error_code cleanupEc;
            fs::remove(tmpPath, cleanupEc);
        } else {
            LOG_INFO("RemoteToml({}/{}): cached to {}",
                     request.channel, request.component, cachePathText);
        }
        out.body = std::move(http.body);
        out.ok = true;
        return out;
    }

    // 5. Total failure — caller handles popup / degraded mode.
    // A derived cache still serves this launch; it is retried against the mirrors next time.
    if (!derivedCacheBody.empty()) {
        LOG_INFO("RemoteToml({}/{}): no mirror has a published copy, using the locally derived cache {}",
                 request.channel, request.component, cachePathText);
        out.body = std::move(derivedCacheBody);
        out.ok = true;
        out.fromCache = true;
        return out;
    }

    // Distinguish all-404 from network failure: the former means upstream has not published, the latter is a local network problem.
    // allNotFound is tightened: at least one mirror must have been tried and all must be 404 (zero attempts
    // from a misconfigured template do not count as "unpublished" but as misconfiguration, which also skips the popup).
    out.allNotFound = !urlTemplates.empty() && notFoundCount == urlTemplates.size();
    if (out.allNotFound) {
        LOG_WARN("RemoteToml({}/{}): upstream has not published (all {} mirrors 404, last URL: {})",
                 request.channel, request.component, urlTemplates.size(),
                 lastUrl.empty() ? "<none>" : lastUrl);
    } else {
        LOG_WARN("RemoteToml({}/{}): no source available (last URL: {} HTTP {})",
                 request.channel, request.component,
                 lastUrl.empty() ? "<none>" : lastUrl, http.status);
    }
    return out;
}

bool Invalidate(const Request& request)
{
    namespace fs = std::filesystem;
    const std::string sha256 = SteamDiagnostics::Sha256Of(request.dllPath);
    if (sha256.empty()) return false;
    fs::path cachePath = CacheDirFor(request) / (sha256 + ".toml");
    std::error_code ec;
    const bool removed = fs::remove(cachePath, ec);
    if (ec) {
        LOG_WARN("RemoteToml({}/{}): failed to remove stale cache {} ({})",
                 request.channel, request.component, cachePath.string(), ec.message());
        return false;
    }
    if (removed) {
        LOG_WARN("RemoteToml({}/{}): removed stale cache {}",
                 request.channel, request.component, cachePath.string());
    }
    return removed;
}

std::vector<CachedBody> ReadOtherCached(const Request& request,
                                        std::string_view excludeSha256,
                                        size_t maxCount)
{
    namespace fs = std::filesystem;
    std::vector<std::pair<fs::file_time_type, fs::path>> files;

    std::error_code ec;
    for (fs::directory_iterator it(CacheDirFor(request), ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path& p = it->path();
        if (p.extension() != ".toml") continue;
        const std::string stem = p.stem().string();
        if (stem.size() != 64 || stem == excludeSha256) continue;
        std::error_code tec;
        const auto t = fs::last_write_time(p, tec);
        if (tec) continue;
        files.emplace_back(t, p);
    }
    std::sort(files.begin(), files.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });

    std::vector<CachedBody> out;
    for (const auto& [t, p] : files) {
        if (out.size() >= maxCount) break;
        std::ifstream ifs(p, std::ios::binary);
        if (!ifs) continue;
        std::string buf((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        if (buf.empty()) continue;
        out.push_back({p.stem().string(), std::move(buf)});
    }
    return out;
}

bool WriteCache(const Request& request, std::string_view sha256, std::string_view body)
{
    namespace fs = std::filesystem;
    if (sha256.empty() || body.empty()) return false;

    const fs::path dir = CacheDirFor(request);
    std::error_code ec;
    fs::create_directories(dir, ec);

    const fs::path finalPath = dir / (std::string(sha256) + ".toml");
    const fs::path tmpPath   = dir / (std::string(sha256) + ".toml.tmp");
    {
        std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            LOG_WARN("RemoteToml({}/{}): could not open {} for writing",
                     request.channel, request.component, tmpPath.string());
            return false;
        }
        ofs.write(body.data(), static_cast<std::streamsize>(body.size()));
        if (!ofs) {
            std::error_code cleanupEc;
            fs::remove(tmpPath, cleanupEc);
            return false;
        }
    }

    fs::remove(finalPath, ec);
    ec.clear();
    fs::rename(tmpPath, finalPath, ec);
    if (ec) {
        LOG_WARN("RemoteToml({}/{}): could not replace {} ({})",
                 request.channel, request.component, finalPath.string(), ec.message());
        std::error_code cleanupEc;
        fs::remove(tmpPath, cleanupEc);
        return false;
    }
    LOG_INFO("RemoteToml({}/{}): wrote {}", request.channel, request.component, finalPath.string());
    return true;
}

} // namespace RemoteToml
