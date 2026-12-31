#include "store/store.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <vector>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "Utils.hpp"
#include "ZipUtil.hpp"
#include "util/sevenzip.hpp"
#include "rapidjson/document.h"
#include "util/http_cache.hpp"
#include "util/icon_decode.hpp"
#include "util/icon_loader.hpp"
#include "util/net_gate.hpp"
#include "util/settings.hpp"
#include <borealis/extern/nlohmann/json.hpp>

static std::string toLowerStr(const std::string& in)
{
    std::string out = in;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return out;
}

static bool fileExistsLocal(const std::string& path)
{
    struct stat st{};
    return stat(path.c_str(), &st) == 0;
}

// Deletion safety net, loaded from romfs:/util/deletionProtection.json
// (mirrored by hpak-repo's tools/publish.py — keep in sync). There are no
// compiled-in defaults: if the JSON is missing or invalid the app aborts
// rather than deleting anything without its safety net.
struct DeletionProtection
{
    std::vector<std::string> exact;
    std::vector<std::string> subtree;
    std::vector<std::string> kaihenAllowedRoots;
};

[[noreturn]] static void abortWithoutSafetyNet()
{
    // Fail closed: deleting without the protection rules could wipe the
    // system, the CFW, or hpak itself.
    abort();
}

static const DeletionProtection& getDeletionProtection()
{
    static const DeletionProtection rules = [] {
        DeletionProtection d;
        FILE* f = fopen("romfs:/util/deletionProtection.json", "rb");
        if (!f)
            abortWithoutSafetyNet();
        std::string content;
        char buf[512];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
            content.append(buf, n);
        fclose(f);
        auto j = nlohmann::json::parse(content, nullptr, false);
        if (j.is_discarded() || !j.is_object())
            abortWithoutSafetyNet();
        auto loadList = [&](const char* key, std::vector<std::string>& out) {
            if (!j.contains(key) || !j[key].is_array() || j[key].empty())
                abortWithoutSafetyNet();
            std::vector<std::string> loaded;
            for (auto& e : j[key])
            {
                if (!e.is_string())
                    abortWithoutSafetyNet();
                std::string v = toLowerStr(e.get<std::string>());
                while (!v.empty() && v.back() == '/')
                    v.pop_back();
                if (key == std::string("subtree") || key == std::string("kaihenAllowedRoots"))
                    v.push_back('/');
                // "sdmc:/" normalizes to "sdmc:" here; entries are matched
                // against the likewise stripped path.
                if ((!v.empty() && v.rfind("sdmc:/", 0) == 0) || v == "sdmc:")
                    loaded.push_back(v);
                else
                    abortWithoutSafetyNet();
            }
            if (loaded.empty())
                abortWithoutSafetyNet();
            out = std::move(loaded);
        };
        loadList("exact", d.exact);
        loadList("subtree", d.subtree);
        loadList("kaihenAllowedRoots", d.kaihenAllowedRoots);
        return d;
    }();
    return rules;
}

// Deletion safety net (rules from romfs:/util/deletionProtection.json).
// Top-level folders may be deleted, but never the exact paths, never
// anything under sdmc:/Nintendo or sdmc:/packages, and under sdmc:/kaihen
// only exact files inside lib/ or plugins/. True = deletion refused.
static bool isDeletionBlockedBySafetyNet(const std::string& path)
{
    std::string lowered = toLowerStr(path);
    while (!lowered.empty() && lowered.back() == '/')
        lowered.pop_back();
    const DeletionProtection& rules = getDeletionProtection();
    for (auto& p : rules.exact)
    {
        if (lowered == p)
            return true;
    }
    for (auto& p : rules.subtree)
    {
        if (lowered.rfind(p, 0) == 0)
            return true;
    }
    if (lowered.rfind("sdmc:/kaihen/", 0) == 0)
    {
        bool allowedRoot = false;
        for (auto& p : rules.kaihenAllowedRoots)
        {
            if (lowered.rfind(p, 0) == 0)
            {
                allowedRoot = true;
                break;
            }
        }
        if (!allowedRoot)
            return true;
        struct stat kst{};
        if (lstat(path.c_str(), &kst) == 0 && S_ISDIR(kst.st_mode) && !S_ISLNK(kst.st_mode))
            return true;
    }
    return false;
}

// Delete a file or directory tree. Only acts inside sdmc:/ and never on the
// root itself, so malformed deletion entries can't wipe the card.
// Returns true when the safety net refused (this entry or anything below it)
// so the caller can warn about a malicious repository.
static bool removePathRecursive(std::string path)
{
    while (!path.empty() && path.back() == '/')
        path.pop_back();
    if (path.rfind("sdmc:/", 0) != 0 || path.size() <= 6)
        return false;
    if (path.find("..") != std::string::npos)
        return false;

    if (isDeletionBlockedBySafetyNet(path))
        return true;

    struct stat st{};
    if (lstat(path.c_str(), &st) != 0)
    {
        std::remove(path.c_str());
        return false;
    }
    // Never traverse symlinks: just unlink the link itself.
    if (S_ISLNK(st.st_mode))
    {
        std::remove(path.c_str());
        return false;
    }
    if (!S_ISDIR(st.st_mode))
    {
        // Single files may live at any depth (e.g. sdmc:/bar.txt).
        std::remove(path.c_str());
        return false;
    }
    DIR* dir = opendir(path.c_str());
    if (!dir)
    {
        std::remove(path.c_str());
        return false;
    }
    bool blocked = false;
    struct dirent* ent;
    while ((ent = readdir(dir)) != nullptr)
    {
        std::string n = ent->d_name;
        if (n == "." || n == "..")
            continue;
        if (removePathRecursive(path + "/" + n))
            blocked = true;
    }
    closedir(dir);
    rmdir(path.c_str());
    return blocked;
}

static std::string readFileToString(const std::string& path)
{
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs)
        return {};
    std::ostringstream ss;
    ss << ifs.rdbuf();
    return ss.str();
}

struct DirectPackageMeta
{
    std::string title;
    std::string author;
    std::string version;
    std::string description;
    std::string details;
    std::string license;
    std::string changelog;
    std::vector<std::string> requiredDeletion;
    std::vector<std::string> userDeletion;
};

static std::vector<std::string> parseStringList(const nlohmann::json& j, const char* key)
{
    std::vector<std::string> out;
    auto it = j.find(key);
    if (it == j.end())
        return out;
    if (it->is_string())
        out.push_back(it->get<std::string>());
    else if (it->is_array())
    {
        for (auto& e : *it)
            if (e.is_string())
                out.push_back(e.get<std::string>());
    }
    return out;
}

static DirectPackageMeta parseDirectPackageJson(const std::string& content)
{
    DirectPackageMeta meta;
    auto j = nlohmann::json::parse(content, nullptr, false);
    if (j.is_discarded() || !j.is_object())
        return meta;

    auto getStr = [&](const char* key) -> std::string {
        if (j.contains(key) && j[key].is_string())
            return j[key].get<std::string>();
        return "";
    };

    meta.title = getStr("title");
    if (meta.title.empty()) meta.title = getStr("name");
    meta.author = getStr("author");
    meta.version = getStr("version");
    meta.description = getStr("description");
    if (meta.description.empty()) meta.description = getStr("short_desc");
    meta.details = getStr("details");
    if (meta.details.empty()) meta.details = getStr("long_desc");
    meta.license = getStr("license");
    meta.changelog = getStr("changelog");
    meta.requiredDeletion = parseStringList(j, "requiredDeletion");
    meta.userDeletion = parseStringList(j, "userDeletion");
    return meta;
}

static std::string sanitizeDirectVersion(std::string ver)
{
    std::string vl = toLowerStr(ver);
    if (ver.empty() || vl == "not found" || vl == "n/a" || vl == "unknown")
        return "1.0.0";
    return ver;
}

std::string StoreManager::repoCacheSlug(const std::string& url)
{
    std::string s = url;
    // Strip scheme
    size_t pos = s.find("://");
    if (pos != std::string::npos) s = s.substr(pos + 3);
    // Strip trailing slashes
    while (!s.empty() && s.back() == '/') s.pop_back();

    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s)
    {
        if (std::isalnum(c)) out.push_back((char)std::tolower(c));
        else out.push_back('_');
    }
    // Collapse multiple underscores
    std::string collapsed;
    bool lastUnderscore = false;
    for (char c : out)
    {
        if (c == '_')
        {
            if (!lastUnderscore) collapsed.push_back(c);
            lastUnderscore = true;
        }
        else
        {
            collapsed.push_back(c);
            lastUnderscore = false;
        }
    }
    // Trim underscores
    size_t start = collapsed.find_first_not_of('_');
    size_t end = collapsed.find_last_not_of('_');
    if (start == std::string::npos) return "repo";
    return collapsed.substr(start, end - start + 1);
}

std::vector<DefaultRepo> StoreManager::getDefaultRepos()
{
    std::vector<DefaultRepo> out;
    FILE* f = fopen("romfs:/util/defaultRepos.json", "rb");
    if (f)
    {
        std::string content;
        char buf[512];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
            content.append(buf, n);
        fclose(f);

        auto j = nlohmann::json::parse(content, nullptr, false);
        if (j.is_object() && j.contains("repos") && j["repos"].is_array())
        {
            for (auto& e : j["repos"])
            {
                if (e.is_object() && e.contains("url") && e["url"].is_string())
                {
                    DefaultRepo d;
                    d.url = e["url"].get<std::string>();
                    if (e.contains("name") && e["name"].is_string())
                        d.name = e["name"].get<std::string>();
                    if (!d.url.empty())
                        out.push_back(std::move(d));
                }
            }
        }
    }
    return out;
}

StoreManager& StoreManager::instance()
{
    static StoreManager mgr;
    return mgr;
}

void StoreManager::init()
{
    if (initialized.load(std::memory_order_acquire))
        return;
    std::lock_guard<std::mutex> ilock(initMutex);
    if (initialized.load(std::memory_order_acquire))
        return;

    // Load the deletion safety net first: without it the app must not run
    // at all (getDeletionProtection aborts on missing/invalid rules).
    getDeletionProtection();

    // Initialize networking (curl/sockets) as needed by libget
    init_networking();

    // Default to the first bundled repo; users can manage repos later.
    // performInitialLoad=false so we can control loading and surface errors.
    // The URL always comes from romfs:/util/defaultRepos.json.
    std::string firstDefault;
    {
        auto defaults = StoreManager::getDefaultRepos();
        if (!defaults.empty() && !defaults[0].url.empty())
            firstDefault = defaults[0].url;
    }
    get = std::make_unique<Get>(configPath, firstDefault, false, "get");

    if (get)
    {
        bool wantDefaults = HpSettings::instance().addDefaultRepos;

        auto findRepo = [&](const std::string& url) -> std::shared_ptr<Repo> {
            for (auto& r : get->getRepos())
                if (r && r->getUrl() == url)
                    return r;
            return nullptr;
        };

        if (wantDefaults)
        {
            // Bundled sources track romfs: re-add missing ones, and re-point
            // entries that carry a default's name but a stale URL.
            auto defaults = StoreManager::getDefaultRepos();
            std::unordered_set<std::string> wantUrls;
            std::unordered_map<std::string, DefaultRepo> byName;
            for (auto& d : defaults)
            {
                if (d.url.empty())
                    continue;
                wantUrls.insert(d.url);
                if (!d.name.empty())
                    byName[d.name] = d;
            }

            std::unordered_map<std::string, std::string> toAdd;
            std::unordered_set<std::string> toRemove;
            std::unordered_map<std::string, bool> addEnabled; // url -> enabled
            for (auto& r : get->getRepos())
            {
                if (!r || wantUrls.count(r->getUrl()))
                    continue;
                auto it = byName.find(r->getName());
                if (it != byName.end())
                {
                    // Same default name, old URL: swap in the romfs URL.
                    toRemove.insert(r->getUrl());
                    addEnabled[it->second.url] = r->isEnabled();
                }
            }
            for (auto& d : defaults)
            {
                if (d.url.empty() || findRepo(d.url))
                    continue;
                if (!addEnabled.count(d.url))
                    addEnabled[d.url] = true;
                toAdd[d.url] = "get";
            }
            if (!toAdd.empty() || !toRemove.empty())
                get->addAndRemoveReposByURL(toAdd, toRemove);
            bool touched = false;
            for (auto& d : defaults)
            {
                if (d.url.empty())
                    continue;
                auto r = findRepo(d.url);
                if (!r)
                    continue;
                if (!d.name.empty() &&
                    (r->getName() == "Default Repo" || r->getName().find('/') != std::string::npos))
                {
                    r->setName(d.name);
                    touched = true;
                }
                auto ae = addEnabled.find(d.url);
                if (ae != addEnabled.end() && r->isEnabled() != ae->second)
                {
                    r->setEnabled(ae->second);
                    touched = true;
                }
            }
            if (touched)
                get->saveRepos();
        }
        else
        {
            // Defaults disabled: drop bundled sources if present (manual adds stay).
            std::unordered_map<std::string, std::string> toAdd;
            std::unordered_set<std::string> toRemove;
            for (auto& d : StoreManager::getDefaultRepos())
            {
                if (!d.url.empty() && findRepo(d.url))
                    toRemove.insert(d.url);
            }
            if (!toRemove.empty())
                get->addAndRemoveReposByURL(toAdd, toRemove);
        }
    }

    // NOTE: initMutex is still held here, so no other thread can observe a
    // half-built `get`. Publish completion with release semantics.
    initialized.store(true, std::memory_order_release);

    // Prime the last-known-good cache from disk so first UI paints have data
    // without touching libget state (UI threads only ever read the cache).
    {
        std::lock_guard<std::mutex> lock(mutex);
        std::lock_guard<std::mutex> clock(cacheMutex);
        if (get)
        {
            cachedPackages = getAllPackagesLocked();
            cachedRepos = getReposLocked();
        }
    }
}

void StoreManager::ensureInitializedAsync(std::function<void()> onDone)
{
    if (initialized.load(std::memory_order_acquire))
    {
        if (onDone)
            brls::sync([onDone]() { onDone(); });
        return;
    }
    brls::async([this, onDone]() {
        init();
        if (onDone)
            brls::sync([onDone]() { onDone(); });
    });
}

std::string StoreManager::getLoadPhase() const
{
    std::lock_guard<std::mutex> lock(cacheMutex);
    return loadPhase;
}

void StoreManager::setLoadProgress(float p, const std::string& phase)
{
    if (p < 0.0f) p = 0.0f;
    if (p > 1.0f) p = 1.0f;
    loadProgress.store(p, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(cacheMutex);
        loadPhase = phase;
    }
}

void StoreManager::notifyProgress(float p, const std::string& phase)
{
    setLoadProgress(p, phase);
    std::vector<PendingRefresh> pending;
    {
        std::lock_guard<std::mutex> lock(callbackMutex);
        pending = pendingRefresh;
    }
    for (auto& pr : pending)
    {
        if (pr.onProgress)
        {
            auto cb = pr.onProgress;
            brls::sync([cb, p, phase]() { cb(p, phase); });
        }
    }
}

void StoreManager::finishRefresh(bool ok, const std::string& err)
{
    setLoadProgress(ok ? 1.0f : loadProgress.load(), ok ? "Done" : err);
    loading.store(false, std::memory_order_release);
    if (ok)
        loadedOnce.store(true, std::memory_order_release);
    std::vector<PendingRefresh> pending;
    {
        std::lock_guard<std::mutex> lock(callbackMutex);
        pending.swap(pendingRefresh);
    }
    {
        std::lock_guard<std::mutex> lock(cacheMutex);
        lastError = err;
    }
    for (auto& pr : pending)
    {
        if (pr.onDone)
        {
            auto cb = pr.onDone;
            brls::sync([cb, ok, err]() { cb(ok, err); });
        }
    }
}

void StoreManager::clearCache()
{
    // Scoped strictly to the HTTP cache dir (flat files only: zip/json bodies
    // plus .meta sidecars), plus the legacy prefill zip name. In-flight
    // install files live directly in tmp/ and are left alone, as are the
    // package registry and extracted icons.
    std::string dir = configPath + "tmp/httpcache/";
    DIR* d = opendir(dir.c_str());
    if (d)
    {
        struct dirent* ent;
        while ((ent = readdir(d)) != nullptr)
        {
            std::string n = ent->d_name;
            if (n == "." || n == "..")
                continue;
            std::remove((dir + n).c_str());
        }
        closedir(d);
    }
    std::remove((configPath + "tmp/icons.zip").c_str());
    std::remove((configPath + "tmp/icons.zip.meta").c_str());
    // Drop disk-derived in-memory caches; binds re-resolve from disk.
    util::clearIconPathCache();
    util::clearDecodedIcons();
}

void StoreManager::shutdown()
{
    shuttingDown.store(true);

    // Abort any in-flight libget/curl transfers
    networking_callback = [](void*, double) -> int { return 1; };
    libget_status_callback = [](int, int, int) -> int { return 1; };
}

void StoreManager::teardown()
{
    std::lock_guard<std::mutex> lock(mutex);
    get.reset();
    initialized.store(false, std::memory_order_release);
    loading.store(false, std::memory_order_release);
    loadProgress.store(0.0f, std::memory_order_release);
    {
        std::lock_guard<std::mutex> clock(cacheMutex);
        cachedPackages.clear();
        cachedRepos.clear();
        lastError.clear();
        loadPhase.clear();
    }
    {
        std::lock_guard<std::mutex> clock(callbackMutex);
        pendingRefresh.clear();
    }
    deinit_networking();
}

std::string StoreManager::getLastError() const
{
    std::lock_guard<std::mutex> lock(cacheMutex);
    return lastError;
}

PackageSnapshot StoreManager::snapshotFrom(const Package& pkg)
{
    PackageSnapshot s;
    s.name         = pkg.getPackageName();
    s.title        = pkg.getTitle();
    s.author       = pkg.getAuthor();
    s.version      = pkg.getVersion();
    s.short_desc   = pkg.getShortDescription();
    s.long_desc    = pkg.getLongDescription();
    s.category     = pkg.getCategory();
    s.updated      = pkg.getUpdatedAt();
    s.license      = pkg.getLicense();
    s.changelog    = pkg.getChangelog();
    s.dependencies = pkg.getDependencies();
    s.requiredDeletion = pkg.getRequiredDeletion();
    s.userDeletion = pkg.getUserDeletion();
    s.undeletable = pkg.isUndeletable();
    s.alwaysInstalled = pkg.isAlwaysInstalled();
    if (auto repo = pkg.getRepo()) { s.repo_name = repo->getName(); s.repo_url = repo->getUrl(); }
    s.url          = pkg.url;
    s.file         = pkg.file;
    s.directUrl    = pkg.directUrl;
    s.path         = pkg.path;
    s.status       = pkg.getStatus();
    s.downloads    = pkg.getDownloadCount();
    s.download_size = pkg.getDownloadSize();
    s.extracted_size = pkg.getExtractedSize();
    s.screens      = pkg.getScreenshotCount();
    s.icon_url     = pkg.getIconUrl();

    // Direct download package: installed state lives in the libget registry
    // (packages/<name>/manifest.install + info.json). Metadata comes from
    // the repo entry, overlaid with the release package.json at load time.
    if (!s.file.empty())
    {
        std::string directBase = !s.directUrl.empty() ? s.directUrl : s.url;
        while (!directBase.empty() && directBase.back() == '/') directBase.pop_back();
        if (!directBase.empty())
            s.icon_url = directBase + "/icon.png";

        std::string manPath = configPath + "packages/" + s.name + "/manifest.install";
        std::string infoPath = configPath + "packages/" + s.name + "/info.json";
        bool manifestExists = fileExistsLocal(manPath);

        // Installed state and metadata come from the registry only: if the
        // manifest isn't there, the package counts as not installed even
        // when payload files happen to exist (and vice versa).
        DirectPackageMeta localMeta = parseDirectPackageJson(readFileToString(infoPath));

        // Fill gaps the repo entry doesn't cover (offline-friendly metadata).
        auto applyMeta = [&](const DirectPackageMeta& m) {
            if (s.title.empty() && !m.title.empty()) s.title = m.title;
            if (s.author.empty() && !m.author.empty()) s.author = m.author;
            if (s.short_desc.empty() && !m.description.empty()) s.short_desc = m.description;
            if (s.long_desc.empty() && !m.details.empty()) s.long_desc = m.details;
            if (s.license.empty() && !m.license.empty()) s.license = m.license;
            if (s.changelog.empty() && !m.changelog.empty()) s.changelog = m.changelog;
            for (auto& p : m.requiredDeletion)
            {
                if (std::find(s.requiredDeletion.begin(), s.requiredDeletion.end(), p) == s.requiredDeletion.end())
                    s.requiredDeletion.push_back(p);
            }
            for (auto& p : m.userDeletion)
            {
                if (std::find(s.userDeletion.begin(), s.userDeletion.end(), p) == s.userDeletion.end())
                    s.userDeletion.push_back(p);
            }
        };
        applyMeta(localMeta);

        std::string localVer = sanitizeDirectVersion(localMeta.version.empty() ? s.version : localMeta.version);
        std::string remoteVer = sanitizeDirectVersion(s.version);

        bool isInstalled = manifestExists;
        if (isInstalled)
        {
            s.status = INSTALLED;
            s.version = localVer;
            // Only a strictly newer remote version is an update; anything
            // else means we are up to date (or ahead — no downgrade offered).
            if (compareVersions(remoteVer, localVer) > 0)
            {
                s.status = UPDATE;
                s.version = remoteVer;
            }
        }
        else
        {
            s.status = GET;
            s.version = remoteVer;
        }
    }

    return s;
}

std::shared_ptr<Package> StoreManager::findPackageLocked(const std::string& name)
{
    if (!get)
        return nullptr;
    return get->findPackage(name);
}

void StoreManager::extractRepoIcons(const std::string& zipPath, const std::string& slug)
{
    UnZip zip(zipPath);
    if (!zip.IsValid())
    {
        zip.Close();
        return;
    }

    auto mapping = zip.GetPathToFilePosMapping();
    for (auto& entry : mapping)
    {
        const std::string& name = entry.first;
        std::string lower = toLowerStr(name);
        std::string pkgName, ext;
        if (lower.size() > 10 && lower.rfind("/icon.png") == lower.size() - 9)
        {
            pkgName = name.substr(0, name.size() - 9);
            ext = ".png";
        }
        else if (lower.size() > 10 && lower.rfind("/icon.jpg") == lower.size() - 9)
        {
            pkgName = name.substr(0, name.size() - 9);
            ext = ".jpg";
        }
        else if (lower.size() > 11 && lower.rfind("/icon.jpeg") == lower.size() - 10)
        {
            pkgName = name.substr(0, name.size() - 10);
            ext = ".jpeg";
        }
        else
            continue;

        while (!pkgName.empty() && (pkgName.front() == '/' || pkgName.front() == '\\')) pkgName.erase(pkgName.begin());
        while (!pkgName.empty() && (pkgName.back() == '/' || pkgName.back() == '\\')) pkgName.pop_back();
        if (pkgName.empty()) continue;

        std::string outDir = configPath + "packages/" + slug + "/" + pkgName;
        // Incremental prefill: an icon already on disk (any extension) is
        // left alone, so repeat refreshes do ~zero SD writes here.
        bool haveIcon = false;
        for (const char* oldExt : {".png", ".jpg", ".jpeg"})
        {
            struct stat st{};
            if (stat((outDir + "/icon" + oldExt).c_str(), &st) == 0 && st.st_size > 0)
            {
                haveIcon = true;
                break;
            }
        }
        if (haveIcon)
            continue;
        mkpath(outDir);
        zip.Extract(outDir + "/icon" + ext, entry.second);
    }

    zip.Close();
}

void StoreManager::seedAlwaysInstalled()
{
    std::lock_guard<std::mutex> lock(mutex);
    if (!get)
        return;
    std::string pkgPath = configPath + "packages/";
    for (auto& p : get->getPackages())
    {
        if (!p || !p->isAlwaysInstalled())
            continue;
        std::string manPath = pkgPath + p->getPackageName() + "/manifest.install";
        std::string infoPath = pkgPath + p->getPackageName() + "/info.json";
        struct stat st{};
        bool haveManifest = (stat(manPath.c_str(), &st) == 0);
        bool haveInfo = (stat(infoPath.c_str(), &st) == 0);
        if (haveManifest && haveInfo)
            continue;
        // Manifest entries: best known payload. Single-file direct packages
        // record their file; anything else gets an (empty but present)
        // manifest so status still resolves to installed.
        std::vector<std::string> entries;
        if (!p->file.empty())
        {
            std::string lowerFile = toLowerStr(p->file);
            bool isArchive = (lowerFile.size() > 4 && lowerFile.rfind(".zip") == lowerFile.size() - 4) ||
                             (lowerFile.size() > 3 && lowerFile.rfind(".7z") == lowerFile.size() - 3);
            if (!isArchive)
            {
                std::string installDir = p->path.empty() ? "sdmc:/switch/" : p->path;
                while (!installDir.empty() && installDir.back() != '/') installDir.push_back('/');
                if (installDir.rfind("sdmc:/", 0) == 0 && installDir.size() > 6)
                    entries.push_back(installDir.substr(6) + p->file);
            }
        }
        mkpath(pkgPath + p->getPackageName());
        if (!haveManifest)
        {
            std::ofstream man(manPath, std::ios::binary | std::ios::trunc);
            if (man)
            {
                for (auto& e : entries)
                    man << "U: " << e << "\n";
            }
        }
        if (!haveInfo)
        {
            nlohmann::json j = nlohmann::json::object();
            j["title"] = p->getTitle();
            j["author"] = p->getAuthor();
            j["version"] = sanitizeDirectVersion(p->getVersion());
            j["description"] = p->getShortDescription();
            j["details"] = p->getLongDescription();
            j["license"] = p->getLicense();
            j["changelog"] = p->getChangelog();
            j["requiredDeletion"] = nlohmann::json::array();
            for (auto& d : p->getRequiredDeletion())
                j["requiredDeletion"].push_back(d);
            j["userDeletion"] = nlohmann::json::array();
            for (auto& d : p->getUserDeletion())
                j["userDeletion"].push_back(d);
            std::ofstream info(infoPath, std::ios::binary | std::ios::trunc);
            if (info)
                info << j.dump(4);
        }
        p->updateStatus(pkgPath);
    }
}

void StoreManager::refresh(std::function<void(bool success, const std::string& error)> onDone, ProgressCallback onProgress)
{
    {
        std::lock_guard<std::mutex> lock(callbackMutex);
        if (loading.load(std::memory_order_acquire))
        {
            pendingRefresh.push_back({std::move(onDone), std::move(onProgress)});
            return;
        }
        loading.store(true, std::memory_order_release);
        pendingRefresh.push_back({std::move(onDone), std::move(onProgress)});
    }
    setLoadProgress(0.0f, "Starting...");

    brls::async([this]() {
        std::string err;
        bool ok = true;

        notifyProgress(0.02f, "Connecting...");
        if (!util::waitForConnection([this]() { return shuttingDown.load(); }))
        {
            ok = false;
            err = "No internet connection";
        }
        else
        {
        try
        {
            notifyProgress(0.05f, "Preparing...");
            init();
            if (shuttingDown.load())
            {
                ok = false;
                err = "Shutting down";
            }
            else
            {
                struct RefreshProgress { std::atomic<float> frac{0.0f}; };
                auto rprog = std::make_shared<RefreshProgress>();
                networking_callback_data = rprog.get();
                libget_status_callback = [](int status, int cur, int total) -> int {
                    auto* st = static_cast<RefreshProgress*>(networking_callback_data);
                    if (!st || total <= 0) return 0;
                    if (status == STATUS_UPDATING_STATUS) st->frac.store(1.0f);
                    else if (status == STATUS_RELOADING) st->frac.store((float)cur / (float)total);
                    return 0;
                };
                networking_callback = [](void* clientp, double p) -> int {
                    auto* st = static_cast<RefreshProgress*>(clientp);
                    if (!st) return 0;
                    float mapped = (float)p * 0.1f; // intra-repo smoothing
                    float prev = st->frac.load();
                    float base = (float)((int)(prev * 10)) / 10.0f;
                    float next = base + mapped;
                    if (next > prev) st->frac.store(next);
                    return 0;
                };

                std::atomic<bool> updateDone{false};
                std::thread progressThread([this, rprog, &updateDone]() {
                    float last = -1.0f;
                    while (!updateDone.load())
                    {
                        float f = rprog->frac.load();
                        if (f != last)
                        {
                            last = f;
                            notifyProgress(0.05f + f * 0.70f, "Loading repo...");
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(120));
                    }
                });

                {
                    try
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        if (get)
                        {
                            get->update();
                        }
                        else
                        {
                            ok = false;
                            err = "Store not initialized";
                        }
                    }
                    catch (...)
                    {
                        updateDone.store(true);
                        if (progressThread.joinable()) progressThread.join();
                        networking_callback = nullptr;
                        libget_status_callback = nullptr;
                        networking_callback_data = nullptr;
                        throw;
                    }
                }

                updateDone.store(true);
                if (progressThread.joinable()) progressThread.join();
                networking_callback = nullptr;
                libget_status_callback = nullptr;
                networking_callback_data = nullptr;
                // Seed always-installed packages (e.g. hpak itself) now that
                // repos are loaded; statuses below then resolve correctly.
                seedAlwaysInstalled();
            }
        }
        catch (const std::exception& e)
        {
            ok = false;
            err = e.what();
        }
        catch (...)
        {
            ok = false;
            err = "Unknown error while refreshing";
        }
        }

        if (!ok)
        {
            finishRefresh(false, err);
            return;
        }

        // Fix up generic "Default Repo" names from remote repo.json
        notifyProgress(0.78f, "Loading repo names...");
        std::vector<std::pair<std::string, std::string>> reposToName; // url, name
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (get)
            {
                for (auto& r : get->getRepos())
                {
                    if (r && r->getName() == "Default Repo")
                        reposToName.push_back({r->getUrl(), ""});
                }
            }
        }
        for (auto& rn : reposToName)
        {
            if (shuttingDown.load()) break;
            std::string base = rn.first;
            while (!base.empty() && base.back() == '/') base.pop_back();
            // Conditional GET with on-disk cache (304 when unchanged); falls
            // back to the previous cache file when the network fails, so names
            // still resolve from stale data instead of host strings.
            std::string cacheFile = configPath + "tmp/httpcache/" + StoreManager::repoCacheSlug(base) + ".repo.json";
            std::string repoJson;
            if (util::downloadCached(base + "/repo.json", cacheFile) || fileExistsLocal(cacheFile))
                repoJson = readFileToString(cacheFile);
            if (!repoJson.empty())
            {
                rapidjson::Document doc;
                doc.Parse(repoJson.c_str());
                if (!doc.HasParseError() && doc.IsObject() && doc.HasMember("name") && doc["name"].IsString())
                    rn.second = doc["name"].GetString();
            }
            if (rn.second.empty())
            {
                size_t hostStart = rn.first.find("://");
                std::string display = (hostStart != std::string::npos) ? rn.first.substr(hostStart + 3) : rn.first;
                while (!display.empty() && display.back() == '/') display.pop_back();
                rn.second = display;
            }
        }
        if (!reposToName.empty())
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (get)
            {
                for (auto& rn : reposToName)
                {
                    if (rn.second.empty()) continue;
                    for (auto& r : get->getRepos())
                    {
                        if (r && r->getUrl() == rn.first && r->getName() == "Default Repo")
                        {
                            r->setName(rn.second);
                            break;
                        }
                    }
                }
                get->saveRepos();
            }
        }

        // Direct-download metadata is overlaid onto packages at load time
        // (GetRepo::loadPackages), so no separate remote fetch is needed here.

        // Download repo icons.zip bundles with bounded-parallel workers using
        // conditional GET: unchanged bundles answer 304 and skip extraction
        // entirely; changed ones are extracted incrementally (icons already on
        // disk are left alone). Repeat refreshes therefore do ~zero icon work.
        notifyProgress(0.85f, "Loading icons...");
        std::vector<std::pair<std::string, std::string>> repoIconZips; // slug, baseUrl
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (get)
            {
                for (auto& r : get->getRepos())
                {
                    if (!r) continue;
                    std::string base = r->getUrl();
                    while (!base.empty() && base.back() == '/') base.pop_back();
                    if (base.empty()) continue;
                    repoIconZips.push_back({StoreManager::repoCacheSlug(base), base});
                }
            }
        }
        if (!repoIconZips.empty())
        {
            std::atomic<size_t> next{0};
            std::atomic<size_t> doneCount{0};
            size_t workerCount = std::min<size_t>(repoIconZips.size(), 4);
            std::vector<std::thread> workers;
            workers.reserve(workerCount);
            for (size_t w = 0; w < workerCount; w++)
            {
                workers.emplace_back([this, &repoIconZips, &next, &doneCount]() {
                    for (;;)
                    {
                        size_t zi = next.fetch_add(1);
                        if (zi >= repoIconZips.size() || shuttingDown.load())
                            break;
                        auto& rz = repoIconZips[zi];
                        float slice0 = 0.85f + (float)zi / (float)repoIconZips.size() * 0.10f;
                        float slice1 = 0.85f + (float)(zi + 1) / (float)repoIconZips.size() * 0.10f;
                        int lastPct = -1;
                        std::string zipPath = configPath + "tmp/httpcache/" + rz.first + ".icons.zip";
                        bool notModified = false;
                        bool dlOk = util::downloadCached(rz.second + "/icons.zip", zipPath, &notModified,
                            [this, slice0, slice1, &lastPct](double frac) {
                                int pct = (int)(frac * 100.0);
                                if (pct == lastPct)
                                    return;
                                lastPct = pct;
                                notifyProgress(slice0 + (float)pct / 100.0f * (slice1 - slice0), "Loading icons...");
                            });
                        if (dlOk && !notModified && !shuttingDown.load())
                            extractRepoIcons(zipPath, rz.first);
                        size_t d = ++doneCount;
                        notifyProgress(0.85f + (float)d / (float)repoIconZips.size() * 0.10f, "Loading icons...");
                    }
                });
            }
            for (auto& t : workers)
                if (t.joinable()) t.join();
            // Prefill may have added/changed icon files: drop the in-memory
            // path cache so binds re-resolve from disk once, then re-cache.
            util::clearIconPathCache();
        }

        // Refresh the last-known-good cache: snapshots need `mutex` (libget
        // state), publishing the result only needs cacheMutex (brief, so UI
        // threads reading the cache never freeze).
        {
            std::vector<PackageSnapshot> pkgs;
            std::vector<RepoSnapshot> repos;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (get)
                {
                    pkgs = getAllPackagesLocked();
                    repos = getReposLocked();
                }
            }
            // Decode every icon on this background thread, right after the
            // meta refresh: file I/O + PNG decode happen here, so list binds
            // later only pay the cheap GPU upload on the UI thread.
            if (!pkgs.empty() && !shuttingDown.load())
            {
                notifyProgress(0.95f, "Decoding icons...");
                for (size_t i = 0; i < pkgs.size(); i++)
                {
                    if (shuttingDown.load())
                        break;
                    auto& p = pkgs[i];
                    std::string dir = configPath + "packages/" + StoreManager::repoCacheSlug(p.repo_url) + "/" + p.name;
                    std::string iconPath = util::resolveCachedIconPath(dir);
                    if (!iconPath.empty())
                        util::decodeIconNow(iconPath);
                    if ((i % 8) == 7)
                        notifyProgress(0.95f + 0.03f * (float)(i + 1) / (float)pkgs.size(), "Decoding icons...");
                }
            }
            {
                std::lock_guard<std::mutex> lock(cacheMutex);
                cachedPackages = std::move(pkgs);
                cachedRepos = std::move(repos);
            }
        }

        notifyProgress(0.99f, "Finishing...");

        finishRefresh(ok, err);
    });
}

void StoreManager::refreshIfNeeded(std::function<void(bool success, const std::string& error)> onDone, ProgressCallback onProgress)
{
    if (loadedOnce.load(std::memory_order_acquire) && !loading.load(std::memory_order_acquire))
    {
        if (onDone)
            brls::sync([onDone]() { onDone(true, ""); });
        return;
    }

    float p = loadProgress.load(std::memory_order_acquire);
    std::string phase = getLoadPhase();
    refresh(std::move(onDone), onProgress);
    if (onProgress)
        brls::sync([onProgress, p, phase]() { onProgress(p, phase); });
}

std::vector<PackageSnapshot> StoreManager::getAllPackagesLocked()
{
    std::vector<PackageSnapshot> out;
    if (!get)
        return out;
    auto pkgs = get->getPackages();
    out.reserve(pkgs.size());
    for (auto& p : pkgs)
    {
        if (p)
            out.push_back(snapshotFrom(*p));
    }
    std::sort(out.begin(), out.end(), [](const PackageSnapshot& a, const PackageSnapshot& b) {
        std::string ta = a.title.empty() ? a.name : a.title;
        std::string tb = b.title.empty() ? b.name : b.title;
        return toLowerStr(ta) < toLowerStr(tb);
    });
    return out;
}

std::vector<PackageSnapshot> StoreManager::getAllPackages()
{
    // UI-safe: pure cache read under the short-lived cacheMutex. The cache is
    // refreshed by background loads (refresh/install/remove); this never
    // touches libget state and never blocks on network I/O.
    std::lock_guard<std::mutex> lock(cacheMutex);
    return cachedPackages;
}

std::vector<PackageSnapshot> StoreManager::getInstalledPackages()
{
    auto all = getAllPackages();
    std::vector<PackageSnapshot> out;
    for (auto& p : all)
        if (p.installed() || p.hasUpdate())
            out.push_back(p);
    return out;
}

std::vector<PackageSnapshot> StoreManager::getUpdatablePackages()
{
    auto all = getAllPackages();
    std::vector<PackageSnapshot> out;
    for (auto& p : all)
        if (p.hasUpdate())
            out.push_back(p);
    return out;
}

std::vector<PackageSnapshot> StoreManager::searchPackages(const std::string& query)
{
    if (query.empty())
        return getAllPackages();

    std::string q = toLowerStr(query);
    auto all = getAllPackages();
    std::vector<PackageSnapshot> out;
    for (auto& p : all)
    {
        std::string hay = toLowerStr(p.title + " " + p.name + " " + p.author + " " + p.short_desc + " " + p.category);
        if (hay.find(q) != std::string::npos)
            out.push_back(p);
    }
    return out;
}

PackageSnapshot StoreManager::getPackage(const std::string& name)
{
    // UI-safe cache read; no libget access, no blocking.
    std::lock_guard<std::mutex> lock(cacheMutex);
    for (auto& s : cachedPackages)
    {
        if (s.name == name)
        {
            brls::Logger::debug("hpak/pkg: '{}' status={} ver='{}' installed={} update={}",
                s.name, s.status, s.version, s.installed(), s.hasUpdate());
            return s;
        }
    }
    return {};
}

std::vector<std::pair<std::string, std::string>> StoreManager::getDependencyViolations(const std::string& name, const std::string& newVersion)
{
    // UI-safe: answered from the cache only. Installed state is already baked
    // into each snapshot (see snapshotFrom), so no libget/disk access here and
    // no chance of blocking on an in-flight refresh.
    std::vector<std::pair<std::string, std::string>> out;
    std::lock_guard<std::mutex> lock(cacheMutex);
    for (auto& p : cachedPackages)
    {
        if (p.name == name)
            continue;
        for (auto& dep : p.dependencies)
        {
            if (dep.name != name)
                continue;
            if (dep.version.empty() || dep.version == "*")
                continue; // unconstrained: can never break
            if (versionSatisfies(newVersion, dep.version))
                continue;
            if (p.installed() || p.hasUpdate())
                out.push_back({p.name, dep.version});
            break;
        }
    }
    return out;
}

// NRO files carry the "NRO0" magic at offset 0x10 of their header. Used to
// reject HTTP error bodies (or truncated transfers) before they replace a
// working binary.
static bool looksLikeNro(const std::string& path)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f)
        return false;
    unsigned char hdr[0x14] = {};
    size_t n = fread(hdr, 1, sizeof(hdr), f);
    fclose(f);
    return n == sizeof(hdr) && std::memcmp(hdr + 0x10, "NRO0", 4) == 0;
}

// Streams src to dst, truncating dst. Used instead of rename, which the device
// refuses for the running hpak.nro; the file is rewritten in place instead.
static bool copyFileContents(const std::string& src, const std::string& dst)
{
    FILE* in = fopen(src.c_str(), "rb");
    if (!in)
        return false;
    FILE* out = fopen(dst.c_str(), "wb");
    if (!out)
    {
        fclose(in);
        return false;
    }
    std::vector<char> buf(64 * 1024);
    bool ok = true;
    size_t n;
    while ((n = fread(buf.data(), 1, buf.size(), in)) > 0)
    {
        if (fwrite(buf.data(), 1, n, out) != n)
        {
            ok = false;
            break;
        }
    }
    if (ferror(in))
        ok = false;
    fclose(in);
    if (fclose(out) != 0)
        ok = false;
    return ok;
}

// Overwrites finalPath with the validated staged file. The existing file is
// first copied to finalPath.old; if writing the new file fails, the copy is
// written back so a failed update never leaves the app truncated.
static bool swapInFile(const std::string& staged, const std::string& finalPath, std::string& err)
{
    const std::string backup = finalPath + ".old";
    const bool hadOld = fileExistsLocal(finalPath);
    if (hadOld && !copyFileContents(finalPath, backup))
    {
        std::remove(backup.c_str());
        err = "Could not back up the installed file";
        return false;
    }
    if (!copyFileContents(staged, finalPath))
    {
        bool restored = !hadOld || copyFileContents(backup, finalPath);
        if (restored)
            std::remove(backup.c_str());
        err = restored ? "Could not write the new file" : "Could not write the new file; old file kept at .old";
        return false;
    }
    if (hadOld)
        std::remove(backup.c_str());
    return true;
}

static const char* kLauncherUrl = "https://github.com/ouncebrew/hpak/releases/latest/download/hpak.nro";

// NRO layout: the NRO header's `size` field is where the asset section ("ASET")
// starts. Its NACP section holds DisplayVersion, a 16-byte string at NACP
// offset 0x3060.
static bool findNacp(FILE* f, long& nacpOff, size_t& nacpSize)
{
    unsigned char h[0x10] = {};
    if (std::fseek(f, 0x10, SEEK_SET) != 0 || std::fread(h, 1, sizeof(h), f) != sizeof(h))
        return false;
    if (std::memcmp(h, "NRO0", 4) != 0)
        return false;
    uint32_t nroSize = 0;
    std::memcpy(&nroSize, h + 8, 4);

    unsigned char a[0x28] = {};
    if (std::fseek(f, (long)nroSize, SEEK_SET) != 0 || std::fread(a, 1, sizeof(a), f) != sizeof(a))
        return false;
    if (std::memcmp(a, "ASET", 4) != 0)
        return false;
    uint64_t off = 0, sz = 0;
    std::memcpy(&off, a + 0x18, 8);
    std::memcpy(&sz, a + 0x20, 8);
    nacpOff = (long)(nroSize + off);
    nacpSize = (size_t)sz;
    return nacpSize >= 0x3070;
}

// DisplayVersion of an NRO, or "" when the file has no readable NACP.
static std::string nroDisplayVersion(const std::string& path)
{
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f)
        return {};
    std::string out;
    long off = 0;
    size_t sz = 0;
    if (findNacp(f, off, sz) && std::fseek(f, off + 0x3060, SEEK_SET) == 0)
    {
        char buf[0x11] = {};
        if (std::fread(buf, 1, 0x10, f) == 0x10)
            out = buf;
    }
    std::fclose(f);
    return out;
}

// True when version a is strictly newer than b. Dotted numbers are compared
// part by part; a missing part counts as 0.
static bool versionNewer(const std::string& a, const std::string& b)
{
    auto parts = [](const std::string& v) {
        std::vector<long> out;
        std::stringstream ss(v);
        std::string seg;
        while (std::getline(ss, seg, '.'))
            out.push_back(std::strtol(seg.c_str(), nullptr, 10));
        return out;
    };
    const auto pa = parts(a);
    const auto pb = parts(b);
    const size_t n = std::max(pa.size(), pb.size());
    for (size_t i = 0; i < n; i++)
    {
        long x = i < pa.size() ? pa[i] : 0;
        long y = i < pb.size() ? pb[i] : 0;
        if (x != y)
            return x > y;
    }
    return false;
}

// Replaces the launcher (the file that launched hpak) with the build from the
// latest GitHub release, so it moves with hpak. The launcher is only replaced
// when the release carries a strictly newer DisplayVersion: "latest" can briefly
// point at an older release, and the launcher must never go backwards. The
// download is validated and swapped in with a backup. Failures are logged and
// do not fail the hpak update.
static void updateLauncher(const std::string& launcher, const std::string& tmpDir)
{
    if (launcher.rfind("sdmc:/", 0) != 0)
        return;
    // Without a readable installed version there is nothing to compare against.
    const std::string installed = nroDisplayVersion(launcher);
    if (installed.empty())
        return;

    const std::string dl = tmpDir + "/hpakldr.new";
    std::remove(dl.c_str());
    const bool downloaded = downloadFileToDisk(kLauncherUrl, dl) && looksLikeNro(dl);
    const std::string offered = downloaded ? nroDisplayVersion(dl) : std::string();
    if (offered.empty() || !versionNewer(offered, installed))
    {
        std::remove(dl.c_str());
        brls::Logger::info("hpak/install: launcher kept at {} (release offers '{}')", installed, offered);
        return;
    }

    std::string err;
    const bool ok = swapInFile(dl, launcher, err);
    std::remove(dl.c_str());
    brls::Logger::info("hpak/install: launcher {} -> {} {}", installed, offered, ok ? "ok" : "failed");
}

bool StoreManager::installDirectOne(const std::string& name, float p0, float p1, ProgressCallback onProgress, std::string& err)
{
    std::string directFile, directBase, pkgName, directPath;
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto pkg = findPackageLocked(name);
        if (!pkg || pkg->file.empty())
        {
            err = "Package not found";
            brls::Logger::error("hpak/install: package '{}' not found", name);
            return false;
        }
        directFile = pkg->file;
        directBase = !pkg->directUrl.empty() ? pkg->directUrl : pkg->url;
        pkgName = pkg->getPackageName();
        directPath = pkg->path;
    }

    auto scale = [p0, p1](float p) { return p0 + p * (p1 - p0); };
    bool ok = false;

    while (!directBase.empty() && directBase.back() == '/') directBase.pop_back();
    std::string lowerFile = toLowerStr(directFile);
    auto isArchiveName = [](const std::string& lower) {
        return (lower.size() > 4 && lower.rfind(".zip") == lower.size() - 4) ||
               (lower.size() > 3 && lower.rfind(".7z") == lower.size() - 3);
    };
    bool isZip = isArchiveName(lowerFile);
    std::string installDir = directPath.empty() ? "sdmc:/switch/" : directPath;
    while (!installDir.empty() && installDir.back() != '/') installDir.push_back('/');

    std::string fileUrl = directBase + "/" + directFile;
    std::string tmpDir = configPath + "tmp";
    mkpath(tmpDir);
    // hpak updating itself. The running build is sdmc:/switch/hpak/run/
    // hpak_main.nro and is never written while hpak runs. The download is
    // staged beside it as hpak_main.new, whatever the repo calls the file, and
    // hpakldr swaps it in before the next launch.
    const bool selfUpdate = (pkgName == "hpak") && !isZip;
    const std::string selfCurrent = "sdmc:/switch/hpak/run/hpak_main.nro";
    const std::string selfStage = "sdmc:/switch/hpak/run/hpak_main.new";

    // Other non-archive payloads are staged in tmp/ and only swapped over the
    // installed file after a validated download (see below).
    const std::string finalPath = selfUpdate ? selfCurrent : installDir + directFile;
    std::string destPath = selfUpdate ? selfStage : (isZip ? (tmpDir + "/" + directFile) : (tmpDir + "/" + directFile + ".part"));
    if (selfUpdate)
        mkpath("sdmc:/switch/hpak/run");
    else if (!isZip)
        mkpath(installDir);

    struct DirectProgress { std::atomic<float> progress{0.0f}; };
    auto dstate = std::make_shared<DirectProgress>();
    networking_callback_data = dstate.get();
    libget_status_callback = nullptr;
    networking_callback = [](void* clientp, double p) -> int {
        auto* st = static_cast<DirectProgress*>(clientp);
        if (!st) return 0;
        float mapped = (float)p;
        float prev = st->progress.load();
        while (mapped > prev && !st->progress.compare_exchange_weak(prev, mapped)) {}
        return 0;
    };

    std::atomic<bool> dlDone{false};
    std::thread progressThread;
    if (onProgress)
    {
        progressThread = std::thread([dstate, onProgress, scale, &dlDone]() {
            int lastPct = -1;
            while (!dlDone.load())
            {
                int pct = (int)(dstate->progress.load() * 100);
                if (pct != lastPct)
                {
                    lastPct = pct;
                    float pval = scale(dstate->progress.load());
                    brls::sync([onProgress, pval]() { onProgress(pval, "Downloading..."); });
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            float pval = scale(1.0f);
            brls::sync([onProgress, pval]() { onProgress(pval, "Downloading..."); });
        });
    }

    brls::Logger::info("hpak/install: downloading '{}' to '{}'", fileUrl, destPath);
    ok = downloadFileToDisk(fileUrl, destPath);

    dlDone.store(true);
    if (progressThread.joinable()) progressThread.join();
    networking_callback = nullptr;
    networking_callback_data = nullptr;

    if (!ok)
    {
        std::remove(destPath.c_str());
        if (err.empty()) err = "Download failed";
        brls::Logger::error("hpak/install: download of '{}' failed", fileUrl);
    }
    else if (!isZip)
    {
        // Validate before touching the installed file: an HTTP error page or
        // a truncated body must never replace a working binary.
        bool valid = true;
        if (selfUpdate || (lowerFile.size() > 4 && lowerFile.rfind(".nro") == lowerFile.size() - 4))
        {
            valid = looksLikeNro(destPath);
        }
        else
        {
            struct stat vst{};
            valid = stat(destPath.c_str(), &vst) == 0 && vst.st_size > 0;
        }
        if (!valid)
        {
            ok = false;
            err = "Downloaded file is invalid";
            brls::Logger::error("hpak/install: '{}' failed validation", fileUrl);
            std::remove(destPath.c_str());
        }
        else if (selfUpdate)
        {
            // Left in place as the staged update; hpakldr applies it on the
            // next launch. The running build is not touched.
            ok = true;
            brls::Logger::info("hpak/install: staged hpak update at '{}'", destPath);
            updateLauncher(launcherPath, tmpDir);

            // Old install locations: sdmc:/switch/hpak.nro (listed by hbmenu)
            // and the switch/hpak/ copies that hpakldr now migrates into run/.
            // The launcher may itself be installed as sdmc:/switch/hpak.nro.
            // Only removed when the launcher is known to live elsewhere: if its
            // path was not received, this file might be the launcher.
            if (!launcherPath.empty() && launcherPath != "sdmc:/switch/hpak.nro")
                std::remove("sdmc:/switch/hpak.nro");
            std::remove("sdmc:/switch/hpak/hpak_main.nro");
            std::remove("sdmc:/switch/hpak/hpak_main.bin");
        }
        else
        {
            ok = swapInFile(destPath, finalPath, err);
            brls::Logger::info("hpak/install: swap into '{}' returned {}", finalPath, ok);
            std::remove(destPath.c_str());
        }
    }

    // Entries for the registry manifest (sdmc:/-relative paths).
    std::vector<std::string> manifestEntries;
    if (ok && !isZip && finalPath.rfind("sdmc:/", 0) == 0 && finalPath.size() > 6)
        manifestEntries.push_back(finalPath.substr(6));

    if (ok && isZip)
    {
        if (onProgress)
        {
            float pval = scale(1.0f);
            brls::sync([onProgress, pval]() { onProgress(pval, "Extracting..."); });
        }
        bool isSevenZip = lowerFile.size() > 3 && lowerFile.rfind(".7z") == lowerFile.size() - 3;
        std::vector<std::string> paths;
        bool extracted = false;
        if (isSevenZip)
        {
            SevenZip sevenZip(destPath);
            if (sevenZip.IsValid())
            {
                paths = sevenZip.PathDump();
                extracted = sevenZip.ExtractAll("sdmc:/") == 0;
                sevenZip.Close();
            }
        }
        else
        {
            UnZip zip(destPath);
            if (zip.IsValid())
            {
                paths = zip.PathDump();
                extracted = zip.ExtractAll("sdmc:/") == 0;
                zip.Close();
            }
        }
        if (extracted)
        {
            for (auto& p : paths)
            {
                std::string clean = p;
                while (!clean.empty() && (clean.front() == '/' || clean.front() == '\\')) clean.erase(clean.begin());
                if (clean.empty()) continue;
                manifestEntries.push_back(clean);
            }
        }
        else
        {
            ok = false;
            err = "Failed to extract archive";
        }
        std::remove(destPath.c_str());
    }

    if (ok)
    {
        nlohmann::json j = nlohmann::json::object();
        bool hasFullRepoMeta = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto pkg = findPackageLocked(name);
            if (pkg)
            {
                hasFullRepoMeta = !pkg->getTitle().empty() && !pkg->getAuthor().empty() &&
                                  !pkg->getVersion().empty() && !pkg->getShortDescription().empty() &&
                                  !pkg->getLongDescription().empty() && !pkg->getLicense().empty() &&
                                  !pkg->getChangelog().empty();
                if (hasFullRepoMeta)
                {
                    j["title"] = pkg->getTitle();
                    j["author"] = pkg->getAuthor();
                    j["version"] = pkg->getVersion();
                    j["description"] = pkg->getShortDescription();
                    j["details"] = pkg->getLongDescription();
                    j["license"] = pkg->getLicense();
                    j["changelog"] = pkg->getChangelog();
                    j["requiredDeletion"] = pkg->getRequiredDeletion();
                    j["userDeletion"] = pkg->getUserDeletion();
                }
            }
        }

        if (!hasFullRepoMeta)
        {
            std::string pkgContent;
            std::string pkgUrl = directBase + "/package.json";
            downloadFileToMemory(pkgUrl, &pkgContent);
            auto parsed = nlohmann::json::parse(pkgContent, nullptr, false);
            if (parsed.is_object())
                j = parsed;
        }

        auto meta = parseDirectPackageJson(j.dump());
        if (meta.version.empty())
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto pkg = findPackageLocked(name);
            if (pkg) meta.version = pkg->getVersion();
        }
        meta.version = sanitizeDirectVersion(meta.version);
        j["version"] = meta.version;

        std::string stored = j.dump(4);

        // Registry entries so direct installs integrate with the standard
        // libget layout (packages/<name>/manifest.install + info.json).
        // info.json carries the full metadata (libget only reads version).
        // Legacy sidecar markers are purged on (re)install.
        std::remove((configPath + "direct/" + pkgName + ".version").c_str());
        std::remove((configPath + "direct/" + pkgName + ".remote").c_str());
        std::remove((configPath + "direct/" + pkgName + ".files").c_str());
        std::string manDir = configPath + "packages/" + pkgName + "/";
        mkpath(manDir);
        if (!manifestEntries.empty())
        {
            std::ofstream man(manDir + "manifest.install", std::ios::binary);
            if (man)
            {
                for (auto& e : manifestEntries)
                    man << "U: " << e << "\n";
            }
        }
        std::ofstream info(manDir + "info.json", std::ios::binary);
        if (info) info << stored;
    }
    else
    {
        if (err.empty()) err = "Download failed";
    }
    return ok;
}

bool StoreManager::installRegularOne(const std::string& name, float p0, float p1, ProgressCallback onProgress, std::string& err)
{
    std::shared_ptr<Package> pkg;
    {
        std::lock_guard<std::mutex> lock(mutex);
        pkg = findPackageLocked(name);
        if (!pkg)
        {
            err = "Package not found";
            brls::Logger::error("hpak/install: package '{}' not found", name);
            return false;
        }
    }

    brls::Logger::info("hpak/install: found '{}' status={} version='{}' url='{}'",
        pkg->getPackageName(), pkg->getStatus(), pkg->getVersion(), pkg->url);

    auto scale = [p0, p1](float p) { return p0 + p * (p1 - p0); };
    bool ok = false;

    // Wire libget global progress callbacks for this install
    struct ProgressState { std::atomic<float> progress{0.0f}; std::atomic<int> phase{0}; };
    auto state = std::make_shared<ProgressState>();

    networking_callback_data = state.get();
    libget_status_callback = [](int status, int, int) -> int {
        auto* st = static_cast<ProgressState*>(networking_callback_data);
        if (!st) return 0;
        st->phase.store(status);
        if (status == STATUS_DOWNLOADING) st->progress.store(std::max(st->progress.load(), 0.0f));
        else if (status == STATUS_ANALYZING) st->progress.store(std::max(st->progress.load(), 0.70f));
        else if (status == STATUS_INSTALLING) st->progress.store(std::max(st->progress.load(), 0.70f));
        return 0;
    };
    networking_callback = [](void* clientp, double p) -> int {
        auto* st = static_cast<ProgressState*>(clientp);
        if (!st) return 0;
        int phase = st->phase.load();
        float mapped = (float)p;
        if (phase == STATUS_DOWNLOADING) mapped = (float)(p * 0.70);
        else if (phase == STATUS_INSTALLING || phase == STATUS_ANALYZING) mapped = 0.70f + (float)(p * 0.30f);
        else mapped = (float)(p * 0.70);
        float prev = st->progress.load();
        while (mapped > prev && !st->progress.compare_exchange_weak(prev, mapped)) {}
        return 0;
    };

    // Periodic UI progress updates while install runs
    std::atomic<bool> installDone{false};
    std::thread progressThread;
    if (onProgress)
    {
        progressThread = std::thread([state, onProgress, scale, &installDone]() {
            int lastPct = -1;
            int lastPhase = -1;
            while (!installDone.load())
            {
                float prog = state->progress.load();
                int phase = state->phase.load();
                int pct = (int)(prog * 100);
                if (pct != lastPct || phase != lastPhase)
                {
                    lastPct = pct; lastPhase = phase;
                    std::string phaseStr = "Working...";
                    if (phase == STATUS_DOWNLOADING) phaseStr = "Downloading...";
                    else if (phase == STATUS_ANALYZING) phaseStr = "Analyzing...";
                    else if (phase == STATUS_INSTALLING) phaseStr = "Extracting...";
                    float pval = scale(prog);
                    brls::sync([onProgress, pval, phaseStr]() { onProgress(pval, phaseStr); });
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            float prog = scale(state->progress.load());
            int phase = state->phase.load();
            std::string phaseStr = (phase == STATUS_INSTALLING) ? "Extracting..." : "Finishing...";
            brls::sync([onProgress, prog, phaseStr]() { onProgress(prog, phaseStr); });
        });
    }

    int ret;
    {
        // Serialize against concurrent refresh/update: libget's package list
        // must not be read (UI) or rewritten (refresh) mid-install. UI readers
        // use try_lock and fall back to cache, so this never freezes the UI.
        std::lock_guard<std::mutex> lock(mutex);
        ret = get->installSingle(*pkg);
    }
    installDone.store(true);
    if (progressThread.joinable()) progressThread.join();

    networking_callback = nullptr;
    libget_status_callback = nullptr;
    networking_callback_data = nullptr;

    ok = (ret == 1);
    brls::Logger::info("hpak/install: installSingle('{}') returned {} (ok={})", name, ret, ok);
    if (!ok)
        err = "Install failed";
    return ok;
}

void StoreManager::installPackage(const std::string& name, std::function<void(bool success, const std::string& error)> onDone, ProgressCallback onProgress)
{
    brls::async([this, name, onDone, onProgress]() {
        bool ok = false;
        std::string err;
        try
        {
            brls::Logger::info("hpak/install: requested '{}'", name);
            init();

            // Resolve the full dependency closure (dependencies first, root last).
            // Version constraints and cycles are validated here; errors abort.
            std::vector<std::string> order;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!findPackageLocked(name))
                {
                    err = "Package not found";
                    brls::Logger::error("hpak/install: package '{}' not found", name);
                }
                else
                {
                    std::vector<std::string> o;
                    std::unordered_set<std::string> visiting, visited;
                    std::string derr;
                    if (!get->resolveDependencies(name, o, visiting, visited, derr))
                        err = derr;
                    else
                        order = std::move(o);
                }
            }
            if (err.empty() && order.empty())
                err = "Package not found";

            if (err.empty())
            {
                int total = (int)order.size();
                for (int i = 0; i < total; i++)
                {
                    const std::string& item = order[i];
                    bool isRoot = (item == name);
                    float p0 = (float)i / total, p1 = (float)(i + 1) / total;

                    bool isDirect = false;
                    int status = 0;
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        auto pkg = findPackageLocked(item);
                        if (!pkg)
                        {
                            err = "Package '" + item + "' not found";
                            break;
                        }
                        isDirect = !pkg->file.empty();
                        status = pkg->getStatus();
                    }

                    if (isDirect)
                    {
                        if (!isRoot)
                        {
                            auto snap = getPackage(item);
                            if (snap.name.empty())
                            {
                                err = "Package '" + item + "' not found";
                                break;
                            }
                            if (snap.installed() && !snap.hasUpdate())
                            {
                                brls::Logger::info("hpak/install: dependency '{}' already satisfied", item);
                                continue;
                            }
                            brls::Logger::info("hpak/install: installing dependency '{}'", item);
                        }
                        if (!installDirectOne(item, p0, p1, onProgress, err))
                            break;
                    }
                    else
                    {
                        if (!isRoot && (status == INSTALLED || status == LOCAL))
                        {
                            brls::Logger::info("hpak/install: dependency '{}' already satisfied", item);
                            continue;
                        }
                        if (!isRoot)
                            brls::Logger::info("hpak/install: installing dependency '{}'", item);
                        if (!installRegularOne(item, p0, p1, onProgress, err))
                            break;
                    }
                }
                ok = err.empty();
            }

            if (ok && onProgress)
                brls::sync([onProgress]() { onProgress(1.0f, "Done"); });

            // Refresh the last-known-good cache (statuses changed).
            {
                std::vector<PackageSnapshot> pkgs;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (get)
                        pkgs = getAllPackagesLocked();
                }
                {
                    std::lock_guard<std::mutex> lock(cacheMutex);
                    cachedPackages = std::move(pkgs);
                }
            }
        }
        catch (const std::exception& e)
        {
            err = e.what();
            ok = false;
            brls::Logger::error("hpak/install: exception for '{}': {}", name, err);
        }
        catch (...)
        {
            err = "Unknown error during install";
            ok = false;
            brls::Logger::error("hpak/install: unknown exception for '{}'", name);
        }

        if (onDone)
            brls::sync([onDone, ok, err]() { onDone(ok, err); });
    });
}
std::vector<RepoSnapshot> StoreManager::getReposLocked()
{
    std::vector<RepoSnapshot> out;
    if (!get)
        return out;
    for (auto& r : get->getRepos())
    {
        if (!r) continue;
        RepoSnapshot s;
        s.name = r->getName();
        s.url = r->getUrl();
        s.enabled = r->isEnabled();
        s.loaded = r->isLoaded();
        out.push_back(std::move(s));
    }
    return out;
}

std::vector<RepoSnapshot> StoreManager::getRepos()
{
    // UI-safe: pure cache read. Refreshed by background loads.
    std::lock_guard<std::mutex> lock(cacheMutex);
    return cachedRepos;
}

void StoreManager::addRepo(const std::string& url, std::function<void(bool success, const std::string& error)> onDone)
{
    brls::async([this, url, onDone]() {
        bool ok = false;
        std::string err;
        try
        {
            init();
            std::string cleanUrl = url;
            while (!cleanUrl.empty() && (cleanUrl.back() == '/' || cleanUrl.back() == ' ' || cleanUrl.back() == '\r' || cleanUrl.back() == '\n'))
                cleanUrl.pop_back();
            size_t start = cleanUrl.find_first_not_of(" \t\r\n");
            if (start != std::string::npos) cleanUrl = cleanUrl.substr(start);
            if (cleanUrl.empty())
            {
                err = "URL is empty";
            }
            else
            {
                // Try to fetch repo name from remote repo.json
                std::string repoName;
                std::string repoJson;
                std::string jsonUrl = cleanUrl + "/repo.json";
                if (downloadFileToMemory(jsonUrl, &repoJson))
                {
                    rapidjson::Document doc;
                    doc.Parse(repoJson.c_str());
                    if (!doc.HasParseError() && doc.IsObject() && doc.HasMember("name") && doc["name"].IsString())
                        repoName = doc["name"].GetString();
                }
                if (repoName.empty())
                {
                    size_t hostStart = cleanUrl.find("://");
                    std::string display = (hostStart != std::string::npos) ? cleanUrl.substr(hostStart + 3) : cleanUrl;
                    while (!display.empty() && display.back() == '/')
                        display.pop_back();
                    repoName = display.empty() ? cleanUrl : display;
                }

                std::lock_guard<std::mutex> lock(mutex);
                bool exists = false;
                for (auto& r : get->getRepos())
                {
                    if (r && r->getUrl() == cleanUrl)
                    {
                        exists = true;
                        break;
                    }
                }
                if (exists)
                {
                    err = "Source already exists";
                }
                else
                {
                    std::unordered_map<std::string, std::string> toAdd;
                    toAdd[cleanUrl] = "get";
                    std::unordered_set<std::string> toRemove;
                    get->addAndRemoveReposByURL(toAdd, toRemove);
                    // Apply name from remote repo.json if available
                    if (!repoName.empty())
                    {
                        for (auto& r : get->getRepos())
                        {
                            if (r && r->getUrl() == cleanUrl)
                            {
                                r->setName(repoName);
                                break;
                            }
                        }
                        get->saveRepos();
                    }
                    ok = true;
                }
            }
        }
        catch (const std::exception& e)
        {
            err = e.what();
        }
        catch (...)
        {
            err = "Unknown error adding source";
        }
        // Publish updated sources to the UI cache (brief locks only).
        {
            std::vector<RepoSnapshot> repos;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (get)
                    repos = getReposLocked();
            }
            {
                std::lock_guard<std::mutex> lock(cacheMutex);
                cachedRepos = std::move(repos);
            }
        }
        if (onDone)
            brls::sync([onDone, ok, err]() { onDone(ok, err); });
    });
}

void StoreManager::removePackage(const std::string& name, std::function<void(bool success, const std::string& error)> onDone, ProgressCallback /*onProgress*/, bool removeUserData)
{
    brls::async([this, name, onDone, removeUserData]() {
        bool ok = false;
        std::string err;
        bool safetyBlocked = false;
        std::string repoLabel;
        try
        {
            init();

            // Block removal when an installed package depends on this one.
            // Flat scan (no recursion), so circular dependencies can't loop here;
            // install-time cycles are already rejected by resolveDependencies.
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!findPackageLocked(name))
                {
                    err = "Package not found";
                }
                else if (findPackageLocked(name)->isUndeletable())
                {
                    err = "Cannot remove '" + name + "': it is marked undeletable by its repository.";
                }
                else
                {
                    std::vector<std::string> blockers;
                    for (auto& p : get->getPackages())
                    {
                        if (!p || p->getPackageName() == name)
                            continue;
                        bool needsIt = false;
                        for (auto& dep : p->getDependencies())
                        {
                            if (dep.name == name)
                            {
                                needsIt = true;
                                break;
                            }
                        }
                        if (!needsIt)
                            continue;
                        bool installed = false;
                        if (!p->file.empty())
                            installed = snapshotFrom(*p).installed();
                        else
                        {
                            int st = p->getStatus();
                            installed = (st == INSTALLED || st == LOCAL || st == UPDATE);
                        }
                        if (installed)
                            blockers.push_back(p->getPackageName());
                    }
                    if (!blockers.empty())
                    {
                        err = "Cannot remove '" + name + "': required by ";
                        for (size_t i = 0; i < blockers.size(); i++)
                        {
                            if (i > 0) err += ", ";
                            err += "'" + blockers[i] + "'";
                        }
                    }
                }
            }
            if (!err.empty())
            {
                ok = false;
            }
            else
            {
            // Gather deletion lists: registry info.json first, live repo fields last.
            std::vector<std::string> requiredDel, userDel;
            {
                std::lock_guard<std::mutex> lock(mutex);
                auto pkg = findPackageLocked(name);
                if (pkg && !pkg->file.empty())
                {
                    auto im = parseDirectPackageJson(readFileToString(configPath + "packages/" + pkg->getPackageName() + "/info.json"));
                    requiredDel = im.requiredDeletion;
                    userDel = im.userDeletion;
                }
                if (pkg)
                {
                    if (auto repo = pkg->getRepo())
                    {
                        repoLabel = repo->getName();
                        if (repoLabel.empty())
                            repoLabel = repo->getUrl();
                    }
                    for (auto& p : pkg->getRequiredDeletion())
                        if (std::find(requiredDel.begin(), requiredDel.end(), p) == requiredDel.end())
                            requiredDel.push_back(p);
                    for (auto& p : pkg->getUserDeletion())
                        if (std::find(userDel.begin(), userDel.end(), p) == userDel.end())
                            userDel.push_back(p);
                }
            }
            safetyBlocked = false;
            for (auto& p : requiredDel)
                if (removePathRecursive(p))
                    safetyBlocked = true;
            if (removeUserData)
            {
                for (auto& p : userDel)
                    if (removePathRecursive(p))
                        safetyBlocked = true;
            }

            std::string directFile, pkgName, directPath;
            bool isDirect = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                auto pkg = findPackageLocked(name);
                if (pkg && !pkg->file.empty())
                {
                    isDirect = true;
                    directFile = pkg->file;
                    pkgName = pkg->getPackageName();
                    directPath = pkg->path;
                }
            }

            if (isDirect)
            {
                std::string lowerFile = toLowerStr(directFile);
                bool isZip = (lowerFile.size() > 4 && lowerFile.rfind(".zip") == lowerFile.size() - 4) ||
                             (lowerFile.size() > 3 && lowerFile.rfind(".7z") == lowerFile.size() - 3);
                if (isZip)
                {
                    // Registry manifest lists every extracted file.
                    std::vector<std::string> zipFiles;
                    {
                        std::ifstream man(configPath + "packages/" + pkgName + "/manifest.install");
                        std::string line;
                        while (std::getline(man, line))
                        {
                            if (!line.empty() && line.back() == '\r') line.pop_back();
                            if (line.size() > 3 && line[1] == ':' && line[2] == ' ') line = line.substr(3);
                            while (!line.empty() && (line.front() == '/' || line.front() == '\\')) line.erase(line.begin());
                            if (line.empty()) continue;
                            zipFiles.push_back(line);
                        }
                    }
                    for (auto& rel : zipFiles)
                        std::remove(("sdmc:/" + rel).c_str());
                }
                else
                {
                    std::string installDir = directPath.empty() ? "sdmc:/switch/" : directPath;
                    while (!installDir.empty() && installDir.back() != '/') installDir.push_back('/');
                    std::remove((installDir + directFile).c_str());
                }
                // Registry entries written at install time.
                std::string manDir = configPath + "packages/" + pkgName + "/";
                std::remove((manDir + "manifest.install").c_str());
                std::remove((manDir + "info.json").c_str());
                rmdir(manDir.c_str());
                // Legacy pre-registry markers (one-generation bridge).
                std::remove((configPath + "direct/" + pkgName + ".version").c_str());
                std::remove((configPath + "direct/" + pkgName + ".remote").c_str());
                ok = true;
            }
            else
            {
                std::lock_guard<std::mutex> lock(mutex);
                auto pkg = findPackageLocked(name);
                if (!pkg)
                {
                    err = "Package not found";
                }
                else
                {
                    int ret = get->remove(*pkg);
                    ok = (ret == 1);
                    if (!ok)
                        err = "Remove failed";
                }
            }
            } // end else: no installed dependents blocking removal

            // A refused protected path means a malicious repository: the
            // uninstall itself completed (blocked entries were skipped), but
            // the user must be told to remove the repo. Never clobber a real
            // failure with this.
            if (safetyBlocked && err.empty())
                err = "Malicious repository detected! " +
                      (repoLabel.empty() ? std::string("Unknown repository") : repoLabel) +
                      " attempted to delete protected system files. Please remove it";

            // Refresh the last-known-good cache (statuses changed).
            {
                std::vector<PackageSnapshot> pkgs;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (get)
                        pkgs = getAllPackagesLocked();
                }
                {
                    std::lock_guard<std::mutex> lock(cacheMutex);
                    cachedPackages = std::move(pkgs);
                }
            }
        }
        catch (const std::exception& e)
        {
            err = e.what();
            ok = false;
        }
        catch (...)
        {
            err = "Unknown error during remove";
            ok = false;
        }

        if (onDone)
            brls::sync([onDone, ok, err]() { onDone(ok, err); });
    });
}

std::vector<std::string> StoreManager::getUnusedDependencies(const std::string& removedName)
{
    std::vector<std::string> orphans;
    std::vector<PackageSnapshot> pkgs;
    {
        std::lock_guard<std::mutex> lock(cacheMutex);
        pkgs = cachedPackages;
    }
    if (pkgs.empty())
        return orphans;

    std::unordered_map<std::string, const PackageSnapshot*> byName;
    for (auto& p : pkgs)
        byName[p.name] = &p;

    std::vector<std::string> order;
    std::unordered_set<std::string> visiting, visited;
    std::function<bool(const std::string&, std::string&)> dfs = [&](const std::string& cur, std::string& err) -> bool {
        if (visited.count(cur))
            return true;
        if (visiting.count(cur))
        {
            err = "Dependency cycle involving '" + cur + "'";
            return false;
        }
        auto it = byName.find(cur);
        if (it == byName.end())
        {
            err = "Package '" + cur + "' not found";
            return false;
        }
        visiting.insert(cur);
        for (auto& dep : it->second->dependencies)
        {
            if (dep.name.empty() || dep.name == cur)
                continue;
            // Missing optional? Treat like libget: unresolvable -> abort.
            if (!byName.count(dep.name))
            {
                err = "Package '" + cur + "' depends on missing package '" + dep.name + "'";
                return false;
            }
            if (!dfs(dep.name, err))
                return false;
        }
        visiting.erase(cur);
        visited.insert(cur);
        order.push_back(cur);
        return true;
    };
    {
        std::string err;
        if (!dfs(removedName, err))
            return orphans;
    }

    auto isInstalledSnap = [](const PackageSnapshot& p) {
        return p.installed() || p.hasUpdate();
    };

    // Packages still required: every direct dependency of an installed package
    // other than the removed one.
    std::unordered_set<std::string> used;
    for (auto& p : pkgs)
    {
        if (p.name == removedName || !isInstalledSnap(p))
            continue;
        for (auto& dep : p.dependencies)
            used.insert(dep.name);
    }

    // Installed closure members that nothing installed still uses.
    // Reverse into dependents-first order for safe sequential removal.
    // Undeletable packages are never offered, even when unused.
    for (auto it = order.rbegin(); it != order.rend(); ++it)
    {
        if (*it == removedName)
            continue;
        if (used.find(*it) != used.end())
            continue;
        auto jt = byName.find(*it);
        if (jt != byName.end() && isInstalledSnap(*jt->second) && !jt->second->undeletable)
            orphans.push_back(*it);
    }
    return orphans;
}

void StoreManager::removeRepo(const std::string& url, std::function<void(bool success, const std::string& error)> onDone)
{
    brls::async([this, url, onDone]() {
        bool ok = false;
        std::string err;
        try
        {
            init();
            {
                std::lock_guard<std::mutex> lock(mutex);
                std::unordered_map<std::string, std::string> toAdd;
                std::unordered_set<std::string> toRemove;
                toRemove.insert(url);
                get->addAndRemoveReposByURL(toAdd, toRemove);
            }
            ok = true;
        }
        catch (const std::exception& e)
        {
            err = e.what();
        }
        catch (...)
        {
            err = "Unknown error removing source";
        }
        // Publish updated sources to the UI cache (brief locks only).
        {
            std::vector<RepoSnapshot> repos;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (get)
                    repos = getReposLocked();
            }
            {
                std::lock_guard<std::mutex> lock(cacheMutex);
                cachedRepos = std::move(repos);
            }
        }
        if (onDone)
            brls::sync([onDone, ok, err]() { onDone(ok, err); });
    });
}
