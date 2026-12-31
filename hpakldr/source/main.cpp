// hpakldr: launches hpak from sdmc:/switch/hpak/run/hpak_main.nro.
//
// hpak never overwrites the file it is running from. A self-update is
// downloaded to sdmc:/switch/hpak/run/hpak_main.new, and this loader swaps it
// in before hpak starts, when nothing is using either file. If hpak_main.nro is
// missing or not a valid NRO, it is downloaded from the latest GitHub release.
//
// The run/ folder is not scanned by hbmenu, so hpak shows up once, as hpakldr.
//
// Nothing is logged.

#include <switch.h>
#include <curl/curl.h>
#include <sys/stat.h>
#include <dirent.h>

#include <cstdio>
#include <vector>
#include <cstring>
#include <string>

namespace
{
const char* kDir = "sdmc:/switch/hpak";
const char* kRunDir = "sdmc:/switch/hpak/run";
const std::string kCurrent = std::string(kRunDir) + "/hpak_main.nro";
const std::string kStaged = std::string(kRunDir) + "/hpak_main.new";
// Older builds kept the install copy here; it is moved into run/ on launch.
const std::string kLegacyBin = std::string(kDir) + "/hpak_main.bin";
const std::string kLegacyNro = std::string(kDir) + "/hpak_main.nro";
const char* kReleaseUrl = "https://github.com/ouncebrew/hpak/releases/latest/download/hpak_main.nro";

// NRO files carry the "NRO0" magic at offset 0x10 of their header.
bool looksLikeNro(const std::string& path)
{
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f)
        return false;
    unsigned char hdr[0x14] = {};
    size_t n = std::fread(hdr, 1, sizeof(hdr), f);
    std::fclose(f);
    return n == sizeof(hdr) && std::memcmp(hdr + 0x10, "NRO0", 4) == 0;
}

// Same CA lookup order as hpak's libget (tlsCaBundlePath).
const char* caBundlePath()
{
    static const char* candidates[] = {
        "sdmc:/kaihen/lib/cacert.pem",
        "sdmc:/lib/cacert.pem",
    };
    for (auto path : candidates)
    {
        struct stat st{};
        if (stat(path, &st) == 0 && st.st_size > 0)
            return path;
    }
    return "romfs:/util/cacert.pem";
}

size_t writeToFile(char* data, size_t size, size_t count, void* userp)
{
    return std::fwrite(data, size, count, static_cast<FILE*>(userp));
}

// Downloads hpak_main.nro from the latest release into kCurrent. The file is
// only moved into place once it has been validated.
bool downloadCurrent()
{
    const std::string part = kCurrent + ".part";
    std::remove(part.c_str());
    FILE* f = std::fopen(part.c_str(), "wb");
    if (!f)
        return false;

    CURL* c = curl_easy_init();
    if (!c)
    {
        std::fclose(f);
        std::remove(part.c_str());
        return false;
    }
    curl_easy_setopt(c, CURLOPT_URL, kReleaseUrl);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, writeToFile);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(c, CURLOPT_CAINFO, caBundlePath());
    curl_easy_setopt(c, CURLOPT_USERAGENT, "hpakldr");
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 30L);

    CURLcode rc = curl_easy_perform(c);
    curl_easy_cleanup(c);
    std::fclose(f);

    if (rc != CURLE_OK || !looksLikeNro(part))
    {
        std::remove(part.c_str());
        return false;
    }
    std::remove(kCurrent.c_str());
    if (std::rename(part.c_str(), kCurrent.c_str()) != 0)
    {
        std::remove(part.c_str());
        return false;
    }
    return true;
}

// Moves a legacy install copy into run/ when run/ has no build yet, then removes
// the legacy files. The legacy .nro name is what hbmenu used to list.
void migrateLegacy()
{
    if (!looksLikeNro(kCurrent) && looksLikeNro(kLegacyBin))
        std::rename(kLegacyBin.c_str(), kCurrent.c_str());
    std::remove(kLegacyBin.c_str());
    std::remove(kLegacyNro.c_str());
}

// A self-update waits in run/hpak_main.new. hpak is not running when this
// loader starts, so the swap is safe. An invalid staged file is discarded.
void applyStaged()
{
    if (!looksLikeNro(kStaged))
    {
        std::remove(kStaged.c_str());
        return;
    }
    std::remove(kCurrent.c_str());
    if (std::rename(kStaged.c_str(), kCurrent.c_str()) != 0)
        std::remove(kStaged.c_str());
}
// hbmenu scans sdmc:/switch/hpak/ for .nro files, so any left there show up as
// extra "hpak" entries. The current build lives in run/, so every .nro directly
// in hpak/ is an old install and is removed. Subfolders are left alone.
// ownPath is this launcher's own path; it is never removed, even if it sits in
// hpak/.
void removeOldNros(const std::string& ownPath)
{
    DIR* dir = opendir(kDir);
    if (!dir)
        return;
    std::vector<std::string> stale;
    while (struct dirent* ent = readdir(dir))
    {
        std::string name = ent->d_name;
        if (name.size() > 4 && name.compare(name.size() - 4, 4, ".nro") == 0)
        {
            std::string path = std::string(kDir) + "/" + name;
            if (path != ownPath)
                stale.push_back(path);
        }
    }
    closedir(dir);
    for (const auto& path : stale)
        std::remove(path.c_str());
}
} // namespace

int main(int argc, char** argv)
{
    // hpak gets its own path as argv[1], so it can keep this launcher's version
    // in step with its own (see hpak's syncLauncherVersion).
    std::string hpakArgs = kCurrent;
    if (argc > 0 && argv[0] && std::strncmp(argv[0], "sdmc:/", 6) == 0)
        hpakArgs += std::string(" ") + argv[0];

    romfsInit();
    socketInitializeDefault();
    curl_global_init(CURL_GLOBAL_ALL);
    mkdir("sdmc:/switch", 0777);
    mkdir(kDir, 0777);
    mkdir(kRunDir, 0777);

    migrateLegacy();
    // Without a known launcher path there is no safe way to tell it apart from
    // an old install, so nothing is removed in that case.
    if (argc > 0 && argv[0] && std::strncmp(argv[0], "sdmc:/", 6) == 0)
        removeOldNros(argv[0]);
    applyStaged();

    int rc = 1;
    if (looksLikeNro(kCurrent) || downloadCurrent())
    {
        Result r = envSetNextLoad(kCurrent.c_str(), hpakArgs.c_str());
        if (!R_FAILED(r))
            rc = 0;
    }

    curl_global_cleanup();
    socketExit();
    romfsExit();
    return rc;
}
