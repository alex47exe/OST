#pragma once

#include "Utils/ProjectInfo.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

// Ordered metadata source resolution for the pattern/IPC lookup.
//
// An entry of [remote] sources is one of:
//   Name     - built-in shorthand: gh-proxy, github-raw, jsdelivr, fork, upstream
//   Template - full URL containing {channel}, {component} and {sha256}
//   Repo     - "owner/name" plus the transports to use for it, expanded here
//
// Header-only and free of runtime dependencies so the ordering rules can be
// exercised on their own. The release packager uses the same repo vocabulary.
namespace MetadataSources {

    struct Source {
        enum class Kind { Name, Template, Repo };

        Kind kind = Kind::Name;
        std::string value;                                // Name: shorthand, Template: URL
        std::string repo;                                 // Repo: "owner/name"
        std::string branch = "{channel}";                 // Repo: ref to read from
        std::string path = "{component}/{sha256}.toml";   // Repo: path below the ref
        std::vector<std::string> via;                     // Repo: transports, in order
    };

    struct Resolved {
        std::vector<std::string> templates;   // ready to expand, in lookup order
        std::vector<std::string> warnings;    // unusable entries, reported by the caller
    };

    inline bool EqualsNoCase(std::string_view a, std::string_view b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            char x = a[i];
            char y = b[i];
            if (x >= 'A' && x <= 'Z') x = static_cast<char>(x - 'A' + 'a');
            if (y >= 'A' && y <= 'Z') y = static_cast<char>(y - 'A' + 'a');
            if (x != y) return false;
        }
        return true;
    }

    inline bool HasPlaceholders(std::string_view text) {
        return text.find("{channel}") != std::string_view::npos &&
               text.find("{component}") != std::string_view::npos &&
               text.find("{sha256}") != std::string_view::npos;
    }

    // "owner/name": exactly one slash, no characters that would break a URL.
    inline bool IsValidRepo(std::string_view repo) {
        if (repo.empty() || repo.find(' ') != std::string_view::npos) return false;
        const auto slash = repo.find('/');
        if (slash == std::string_view::npos || slash == 0 || slash + 1 >= repo.size()) return false;
        if (repo.find('/', slash + 1) != std::string_view::npos) return false;
        for (char c : repo) {
            const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
                            c == '/';
            if (!ok) return false;
        }
        return true;
    }

    inline Source MakeRepo(std::string repo,
                           std::string branch = "{channel}",
                           std::string path = "{component}/{sha256}.toml",
                           std::vector<std::string> via = {}) {
        Source s;
        s.kind = Source::Kind::Repo;
        s.repo = std::move(repo);
        s.branch = std::move(branch);
        s.path = std::move(path);
        s.via = std::move(via);
        return s;
    }

    inline Source MakeTemplate(std::string url) {
        Source s;
        s.kind = Source::Kind::Template;
        s.value = std::move(url);
        return s;
    }

    // Built-in shorthand. `upstream` keeps the tracker's layout: the channel is a
    // directory under `main` instead of a branch name.
    inline bool SourceFromName(std::string_view name, Source& out) {
        if (EqualsNoCase(name, "gh-proxy") || EqualsNoCase(name, "ghproxy")) {
            out = MakeRepo(ProjectInfo::kRepo, "{channel}", "{component}/{sha256}.toml",
                           {"gh-proxy"});
            return true;
        }
        if (EqualsNoCase(name, "github-raw") || EqualsNoCase(name, "github") ||
            EqualsNoCase(name, "raw")) {
            out = MakeRepo(ProjectInfo::kRepo, "{channel}", "{component}/{sha256}.toml",
                           {"gh-raw"});
            return true;
        }
        if (EqualsNoCase(name, "jsdelivr")) {
            out = MakeRepo(ProjectInfo::kRepo, "{channel}", "{component}/{sha256}.toml",
                           {"jsdelivr"});
            return true;
        }
        if (EqualsNoCase(name, "fork") || EqualsNoCase(name, "mat")) {
            out = MakeRepo(ProjectInfo::kForkRepo, "{channel}", "{component}/{sha256}.toml",
                           {"gh-raw"});
            return true;
        }
        if (EqualsNoCase(name, "upstream") || EqualsNoCase(name, "tracker")) {
            out = MakeRepo(ProjectInfo::kUpstreamRepo, "main",
                           "{channel}/{component}/{sha256}.toml", {"gh-raw"});
            return true;
        }
        return false;
    }

    inline std::string ExpandTransport(const Source& source, std::string_view transport) {
        const std::string raw = "https://raw.githubusercontent.com/" + source.repo + "/" +
                                source.branch + "/" + source.path;
        if (EqualsNoCase(transport, "gh-raw") || EqualsNoCase(transport, "github-raw") ||
            EqualsNoCase(transport, "raw")) {
            return raw;
        }
        if (EqualsNoCase(transport, "gh-proxy") || EqualsNoCase(transport, "ghproxy")) {
            return "https://gh-proxy.com/" + raw;
        }
        if (EqualsNoCase(transport, "jsdelivr")) {
            return "https://cdn.jsdelivr.net/gh/" + source.repo + "@" + source.branch + "/" +
                   source.path;
        }
        return {};
    }

    inline void AddUnique(std::vector<std::string>& out, std::string_view template_) {
        if (template_.empty()) return;
        if (std::find(out.begin(), out.end(), template_) != out.end()) return;
        out.emplace_back(template_);
    }

    inline void ExpandSource(const Source& source, Resolved& out) {
        switch (source.kind) {
        case Source::Kind::Template:
            if (HasPlaceholders(source.value)) {
                AddUnique(out.templates, source.value);
            } else {
                out.warnings.push_back(
                    "ignoring [remote] source template '" + source.value +
                    "': needs {channel}, {component} and {sha256}");
            }
            return;

        case Source::Kind::Repo: {
            if (!IsValidRepo(source.repo)) {
                out.warnings.push_back("ignoring [remote] source repo '" + source.repo +
                                       "': expected owner/name");
                return;
            }
            Source spec = source;
            if (spec.branch.empty()) spec.branch = "{channel}";
            if (spec.path.empty()) spec.path = "{component}/{sha256}.toml";

            std::vector<std::string> transports = spec.via;
            if (transports.empty()) transports = {"gh-proxy", "gh-raw"};
            for (const auto& transport : transports) {
                const std::string url = ExpandTransport(spec, transport);
                if (url.empty()) {
                    out.warnings.push_back("ignoring unknown transport '" + transport +
                                           "' for repo " + spec.repo +
                                           " (use gh-raw, gh-proxy or jsdelivr)");
                    continue;
                }
                AddUnique(out.templates, url);
            }
            return;
        }

        case Source::Kind::Name:
        default: {
            Source named;
            if (!SourceFromName(source.value, named)) {
                out.warnings.push_back(
                    "ignoring unknown [remote] source '" + source.value +
                    "' (use a built-in name, owner/repo with via, or a URL template)");
                return;
            }
            ExpandSource(named, out);
            return;
        }
        }
    }

    // `configured` is the [remote] sources list. When it is set it replaces the
    // built-in chain outright. `order` (gh-proxy-first / github-first) only
    // shapes that default chain, and `urlTemplate` is the legacy single-source
    // override, used when `configured` is empty.
    inline Resolved Resolve(std::string_view order,
                            const std::vector<Source>& configured,
                            std::string_view urlTemplate) {
        Resolved out;

        if (!configured.empty()) {
            for (const auto& source : configured) ExpandSource(source, out);
            if (!out.templates.empty()) {
                if (!urlTemplate.empty()) {
                    out.warnings.push_back(
                        "[remote] url_template is ignored because sources is set");
                }
                return out;
            }
            out.warnings.push_back(
                "[remote] sources resolved to nothing; using the built-in chain");
        }

        if (!urlTemplate.empty()) {
            if (HasPlaceholders(urlTemplate)) {
                AddUnique(out.templates, urlTemplate);
                return out;
            }
            out.warnings.push_back(
                "[remote] url_template needs {channel}, {component} and {sha256}; "
                "using the built-in chain");
        }

        const bool githubFirst = (order == "github-first");
        const char* defaults[] = {"gh-proxy", "github-raw", "jsdelivr", "fork", "upstream"};
        const char* reordered[] = {"github-raw", "gh-proxy", "jsdelivr", "fork", "upstream"};
        for (const char* name : (githubFirst ? reordered : defaults)) {
            Source source;
            if (!SourceFromName(name, source)) continue;
            ExpandSource(source, out);
        }
        return out;
    }

} // namespace MetadataSources
