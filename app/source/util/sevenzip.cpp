#include "util/sevenzip.hpp"

#include <cstdio>
#include <cstring>
#include <new>
#include <vector>

#include "Utils.hpp"
#include "lzma/7z.h"
#include "lzma/7zAlloc.h"
#include "lzma/7zCrc.h"

namespace
{

constexpr size_t kLookSize = 1 << 15;
constexpr size_t kWriteChunk = 1 << 16;

// Seekable look-ahead stream over a FILE, as required by SzArEx_Open.
struct FileLookStream
{
    ILookInStream vt;
    FILE* file = nullptr;
    Byte buf[kLookSize];
    size_t bufPos = 0; // consumed bytes within buf
    size_t bufLen = 0; // valid bytes within buf
};

SRes SzLook_Look(ILookInStreamPtr p, const void** buf, size_t* size)
{
    FileLookStream* s = (FileLookStream*)(void*)p;
    if (s->bufPos == s->bufLen)
    {
        s->bufLen = fread(s->buf, 1, kLookSize, s->file);
        s->bufPos = 0;
    }
    *buf = s->buf + s->bufPos;
    *size = s->bufLen - s->bufPos;
    return SZ_OK;
}

SRes SzLook_Skip(ILookInStreamPtr p, size_t offset)
{
    FileLookStream* s = (FileLookStream*)(void*)p;
    size_t avail = s->bufLen - s->bufPos;
    if (offset <= avail)
    {
        s->bufPos += offset;
        return SZ_OK;
    }
    s->bufPos = s->bufLen = 0;
    if (fseek(s->file, (long)(offset - avail), SEEK_CUR) != 0)
        return SZ_ERROR_FAIL;
    return SZ_OK;
}

SRes SzLook_Read(ILookInStreamPtr p, void* buf, size_t* size)
{
    FileLookStream* s = (FileLookStream*)(void*)p;
    size_t want = *size;
    size_t done = 0;
    size_t avail = s->bufLen - s->bufPos;
    if (avail > 0)
    {
        if (avail > want)
            avail = want;
        memcpy(buf, s->buf + s->bufPos, avail);
        s->bufPos += avail;
        done += avail;
    }
    if (done < want)
    {
        size_t got = fread((Byte*)buf + done, 1, want - done, s->file);
        done += got;
    }
    *size = done;
    return SZ_OK;
}

SRes SzLook_Seek(ILookInStreamPtr p, Int64* pos, ESzSeek origin)
{
    FileLookStream* s = (FileLookStream*)(void*)p;
    int whence = (origin == SZ_SEEK_SET) ? SEEK_SET : (origin == SZ_SEEK_CUR) ? SEEK_CUR : SEEK_END;
    s->bufPos = s->bufLen = 0;
    if (fseek(s->file, (long)*pos, whence) != 0)
        return SZ_ERROR_FAIL;
    *pos = ftell(s->file);
    return SZ_OK;
}

void AppendUtf8(std::string& out, unsigned code)
{
    if (code < 0x80)
        out += (char)code;
    else if (code < 0x800)
    {
        out += (char)(0xC0 | (code >> 6));
        out += (char)(0x80 | (code & 0x3F));
    }
    else if (code < 0x10000)
    {
        out += (char)(0xE0 | (code >> 12));
        out += (char)(0x80 | ((code >> 6) & 0x3F));
        out += (char)(0x80 | (code & 0x3F));
    }
    else
    {
        out += (char)(0xF0 | (code >> 18));
        out += (char)(0x80 | ((code >> 12) & 0x3F));
        out += (char)(0x80 | ((code >> 6) & 0x3F));
        out += (char)(0x80 | (code & 0x3F));
    }
}

// 7z names are UTF-16LE and use backslashes; the SD card wants UTF-8 with
// forward slashes, matching what UnZip produces.
std::string ToSdPath(const UInt16* name, size_t len)
{
    std::string out;
    for (size_t i = 0; i < len; i++)
    {
        unsigned c = name[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < len)
        {
            unsigned lo = name[i + 1];
            if (lo >= 0xDC00 && lo <= 0xDFFF)
            {
                c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                i++;
            }
        }
        if (c == '\\')
            out += '/';
        else
            AppendUtf8(out, c);
    }
    while (!out.empty() && (out.front() == '/' || out.front() == '\\'))
        out.erase(out.begin());
    return out;
}

} // namespace

SevenZip::SevenZip(const std::string& path)
    : archivePath(path), archive(nullptr), stream(nullptr), opened(false)
{
}

SevenZip::~SevenZip()
{
    Close();
}

void SevenZip::Close()
{
    if (archive)
    {
        ISzAlloc allocImp = { SzAlloc, SzFree };
        SzArEx_Free((CSzArEx*)archive, &allocImp);
        delete (CSzArEx*)archive;
        archive = nullptr;
    }
    if (stream)
    {
        FileLookStream* s = (FileLookStream*)stream;
        if (s->file)
            fclose(s->file);
        delete s;
        stream = nullptr;
    }
    opened = false;
}

bool SevenZip::Open()
{
    if (opened)
        return archive != nullptr;
    opened = true;
    Close();
    opened = true;

    CrcGenerateTable();

    FILE* f = fopen(archivePath.c_str(), "rb");
    if (!f)
        return false;
    FileLookStream* s = new (std::nothrow) FileLookStream();
    if (!s)
    {
        fclose(f);
        return false;
    }
    s->vt.Look = SzLook_Look;
    s->vt.Skip = SzLook_Skip;
    s->vt.Read = SzLook_Read;
    s->vt.Seek = SzLook_Seek;
    s->file = f;

    CSzArEx* db = new (std::nothrow) CSzArEx();
    if (!db)
    {
        fclose(f);
        delete s;
        return false;
    }
    SzArEx_Init(db);
    ISzAlloc allocImp = { SzAlloc, SzFree };
    ISzAlloc allocTempImp = { SzAllocTemp, SzFreeTemp };
    if (SzArEx_Open(db, &s->vt, &allocImp, &allocTempImp) != SZ_OK)
    {
        SzArEx_Free(db, &allocImp);
        delete db;
        fclose(f);
        delete s;
        return false;
    }
    archive = db;
    stream = s;
    return true;
}

bool SevenZip::IsValid()
{
    return Open();
}

std::vector<std::string> SevenZip::PathDump()
{
    std::vector<std::string> paths;
    if (!Open())
        return paths;
    CSzArEx* db = (CSzArEx*)archive;
    for (UInt32 i = 0; i < db->NumFiles; i++)
    {
        if (SzArEx_IsDir(db, i))
            continue;
        size_t len = SzArEx_GetFileNameUtf16(db, i, nullptr);
        if (len == 0)
            continue;
        std::vector<UInt16> name(len);
        SzArEx_GetFileNameUtf16(db, i, name.data());
        // len includes the null terminator.
        std::string path = ToSdPath(name.data(), len > 0 ? len - 1 : 0);
        if (!path.empty())
            paths.push_back(path);
    }
    return paths;
}

int SevenZip::ExtractAll(const std::string& dirToExtract)
{
    if (!Open())
        return -1;
    CSzArEx* db = (CSzArEx*)archive;
    ILookInStream* look = &((FileLookStream*)stream)->vt;
    ISzAlloc allocImp = { SzAlloc, SzFree };
    ISzAlloc allocTempImp = { SzAllocTemp, SzFreeTemp };

    UInt32 blockIndex = 0xFFFFFFFF;
    Byte* outBuffer = nullptr;
    size_t outBufferSize = 0;
    int rc = 0;

    for (UInt32 i = 0; i < db->NumFiles && rc == 0; i++)
    {
        if (SzArEx_IsDir(db, i))
            continue;
        size_t len = SzArEx_GetFileNameUtf16(db, i, nullptr);
        if (len == 0)
            continue;
        std::vector<UInt16> name(len);
        SzArEx_GetFileNameUtf16(db, i, name.data());
        std::string rel = ToSdPath(name.data(), len - 1);
        if (rel.empty())
            continue;

        size_t offset = 0;
        size_t outSize = 0;
        if (SzArEx_Extract(db, look, i, &blockIndex, &outBuffer, &outBufferSize,
                           &offset, &outSize, &allocImp, &allocTempImp) != SZ_OK)
        {
            rc = -2;
            break;
        }

        std::string dest = dirToExtract + "/" + rel;
        size_t slash = dest.find_last_of('/');
        if (slash != std::string::npos)
            CreateSubfolder(dest.substr(0, slash));
        FILE* out = fopen(dest.c_str(), "wb");
        if (!out)
        {
            rc = -3;
            break;
        }
        size_t done = 0;
        while (done < outSize)
        {
            size_t chunk = outSize - done;
            if (chunk > kWriteChunk)
                chunk = kWriteChunk;
            if (fwrite(outBuffer + offset + done, 1, chunk, out) != chunk)
                break;
            done += chunk;
        }
        fclose(out);
        if (done != outSize)
            rc = -4;
    }

    if (outBuffer)
        allocImp.Free(&allocImp, outBuffer);
    return rc;
}
