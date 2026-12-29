// hpakldr: launches hpak without running hpak_main.nro from its install path.
//
// Each launch copies sdmc:/switch/hpak/hpak_main.nro to
// sdmc:/switch/hpak/run/hpak_main.nro and chain-loads that copy. The install
// file is only open while it is being copied, so hpak can overwrite it during a
// self-update while hpak itself runs from the copy. If hpak_main.nro is missing
// or not a valid NRO, it is downloaded from the latest GitHub release first.
//
// Log: sdmc:/switch/hpak/hpakldr.log

#include <switch.h>
#include <curl/curl.h>
#include <sys/stat.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

namespace
{
const char* kDir = "sdmc:/switch/hpak";
const char* kRunDir = "sdmc:/switch/hpak/run";
const std::string kMain = std::string(kDir) + "/hpak_main.nro";
const std::string kRun = std::string(kRunDir) + "/hpak_main.nro";
const char* kLogPath = "sdmc:/switch/hpak/hpakldr.log";
const char* kReleaseUrl = "https://github.com/ouncebrew/hpak/releases/latest/download/hpak_main.nro";

void logf(const char* fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::printf("%s\n", buf);
    if (FILE* f = std::fopen(kLogPath, "a"))
    {
        std::fprintf(f, "%s\n", buf);
        std::fclose(f);
    }
}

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

// Downloads hpak_main.nro from the latest release. The file is only moved into
// place once it has been validated, so a failed download never replaces a
// working install.
bool downloadMain()
{
    const std::string part = kMain + ".part";
    std::remove(part.c_str());
    FILE* f = std::fopen(part.c_str(), "wb");
    if (!f)
    {
        logf("hpakldr: cannot create '%s'", part.c_str());
        return false;
    }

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

    if (rc != CURLE_OK)
    {
        logf("hpakldr: download failed: %s", curl_easy_strerror(rc));
        std::remove(part.c_str());
        return false;
    }
    if (!looksLikeNro(part))
    {
        logf("hpakldr: download is not a valid NRO");
        std::remove(part.c_str());
        return false;
    }
    std::remove(kMain.c_str());
    if (std::rename(part.c_str(), kMain.c_str()) != 0)
    {
        logf("hpakldr: could not move download into place");
        std::remove(part.c_str());
        return false;
    }
    logf("hpakldr: downloaded hpak_main.nro");
    return true;
}

// Copies the install file to the run copy. Streams in chunks so the install
// file is closed again as soon as the copy is done.
bool copyStreamed(const std::string& src, const std::string& dst)
{
    FILE* in = std::fopen(src.c_str(), "rb");
    if (!in)
        return false;
    FILE* out = std::fopen(dst.c_str(), "wb");
    if (!out)
    {
        std::fclose(in);
        return false;
    }
    static char buf[64 * 1024];
    bool ok = true;
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), in)) > 0)
    {
        if (std::fwrite(buf, 1, n, out) != n)
        {
            ok = false;
            break;
        }
    }
    if (std::ferror(in))
        ok = false;
    std::fclose(in);
    if (std::fclose(out) != 0)
        ok = false;
    return ok;
}

bool refreshRunCopy()
{
    const std::string part = kRun + ".part";
    std::remove(part.c_str());
    if (!copyStreamed(kMain, part) || !looksLikeNro(part))
    {
        logf("hpakldr: could not copy hpak_main.nro to run/");
        std::remove(part.c_str());
        return false;
    }
    std::remove(kRun.c_str());
    if (std::rename(part.c_str(), kRun.c_str()) != 0)
    {
        logf("hpakldr: could not move run copy into place");
        std::remove(part.c_str());
        return false;
    }
    return true;
}
} // namespace

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    romfsInit();
    socketInitializeDefault();
    curl_global_init(CURL_GLOBAL_ALL);
    mkdir("sdmc:/switch", 0777);
    mkdir(kDir, 0777);
    mkdir(kRunDir, 0777);

    logf("hpakldr: start");

    int rc = 1;
    if (looksLikeNro(kMain) || downloadMain())
    {
        if (refreshRunCopy())
        {
            Result r = envSetNextLoad(kRun.c_str(), kRun.c_str());
            if (R_FAILED(r))
                logf("hpakldr: envSetNextLoad failed: 0x%08x", (unsigned)r);
            else
                rc = 0;
        }
    }

    if (rc != 0)
    {
        logf("hpakldr: could not start hpak; see log above");
        svcSleepThread(10000000000ULL); // leave the error on screen briefly
    }

    curl_global_cleanup();
    socketExit();
    romfsExit();
    return rc;
}
