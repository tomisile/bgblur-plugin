// movinspect.cpp - read-only health check of a QuickTime .mov / .mp4 file.
//   movinspect.exe <file.mov>
// Lists the top-level boxes, each track's codec / frame count / frame rate, and checks that every frame the
// index (moov) refers to lies inside the file and inside the media data (mdat).
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

static FILE* g;
static uint64_t g_size;

static uint32_t BE32(const unsigned char* p) { return (uint32_t(p[0]) << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
static uint64_t BE64(const unsigned char* p) { return (uint64_t(BE32(p)) << 32) | BE32(p + 4); }

static bool ReadAt(uint64_t off, void* buf, size_t n)
{
    if (_fseeki64(g, static_cast<long long>(off), SEEK_SET) != 0) return false;
    return fread(buf, 1, n, g) == n;
}

struct Box { uint64_t off, size, hdr; std::string type; };

static std::vector<Box> Children(uint64_t start, uint64_t end)
{
    std::vector<Box> out;
    uint64_t p = start;
    while (p + 8 <= end)
    {
        unsigned char h[16];
        if (!ReadAt(p, h, 8)) break;
        uint64_t size = BE32(h);
        std::string type(reinterpret_cast<char*>(h + 4), 4);
        uint64_t hdr = 8;
        if (size == 1) { if (!ReadAt(p + 8, h + 8, 8)) break; size = BE64(h + 8); hdr = 16; }
        else if (size == 0) size = end - p; // runs to end of file
        if (size < hdr) { printf("  !! box '%s' at %llu has invalid size %llu\n", type.c_str(), (unsigned long long)p, (unsigned long long)size); break; }
        out.push_back({p, size, hdr, type});
        if (p + size > end)
        {
            printf("  !! box '%s' at %llu claims %llu bytes but only %llu remain (file cut short)\n", type.c_str(),
                (unsigned long long)p, (unsigned long long)size, (unsigned long long)(end - p));
            break;
        }
        p += size;
    }
    return out;
}

static const Box* Find(const std::vector<Box>& v, const char* t)
{
    for (auto& b : v) if (b.type == t) return &b;
    return nullptr;
}

static std::vector<unsigned char> Payload(const Box& b)
{
    std::vector<unsigned char> d(static_cast<size_t>(std::min<uint64_t>(b.size - b.hdr, 512ull << 20)));
    ReadAt(b.off + b.hdr, d.data(), d.size());
    return d;
}

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2) { printf("usage: movinspect <file>\n"); return 2; }
    g = _wfopen(argv[1], L"rb");
    if (!g) { printf("cannot open\n"); return 1; }
    _fseeki64(g, 0, SEEK_END);
    g_size = static_cast<uint64_t>(_ftelli64(g));
    printf("file size: %llu bytes\n", (unsigned long long)g_size);

    auto top = Children(0, g_size);
    printf("top-level boxes:\n");
    uint64_t mdatStart = 0, mdatEnd = 0;
    for (auto& b : top)
    {
        printf("  %-4s at %12llu, %12llu bytes\n", b.type.c_str(), (unsigned long long)b.off, (unsigned long long)b.size);
        if (b.type == "mdat") { mdatStart = b.off + b.hdr; mdatEnd = b.off + b.size; }
    }
    const Box* moov = Find(top, "moov");
    if (!moov) { printf("RESULT: no 'moov' index box - players cannot find any frames (recording not finalised)\n"); return 0; }

    auto mv = Children(moov->off + moov->hdr, moov->off + moov->size);
    if (const Box* mvhd = Find(mv, "mvhd"))
    {
        auto d = Payload(*mvhd);
        uint32_t ts = d[0] == 1 ? BE32(&d[20]) : BE32(&d[12]);
        uint64_t dur = d[0] == 1 ? BE64(&d[24]) : BE32(&d[16]);
        printf("movie duration: %.2f s\n", ts ? double(dur) / ts : 0.0);
    }
    int problems = 0;
    for (auto& t : mv)
    {
        if (t.type != "trak") continue;
        auto tk = Children(t.off + t.hdr, t.off + t.size);
        const Box* mdia = Find(tk, "mdia");
        if (!mdia) continue;
        auto md = Children(mdia->off + mdia->hdr, mdia->off + mdia->size);
        std::string handler = "?";
        if (const Box* hdlr = Find(md, "hdlr")) { auto d = Payload(*hdlr); handler.assign(reinterpret_cast<char*>(&d[8]), 4); }
        uint32_t ts = 0; uint64_t dur = 0;
        if (const Box* mdhd = Find(md, "mdhd"))
        {
            auto d = Payload(*mdhd);
            ts = d[0] == 1 ? BE32(&d[20]) : BE32(&d[12]);
            dur = d[0] == 1 ? BE64(&d[24]) : BE32(&d[16]);
        }
        const Box* minf = Find(md, "minf");
        if (!minf) continue;
        auto mi = Children(minf->off + minf->hdr, minf->off + minf->size);
        const Box* stbl = Find(mi, "stbl");
        if (!stbl) continue;
        auto st = Children(stbl->off + stbl->hdr, stbl->off + stbl->size);

        std::string codec = "?";
        if (const Box* stsd = Find(st, "stsd")) { auto d = Payload(*stsd); if (d.size() >= 16) codec.assign(reinterpret_cast<char*>(&d[12]), 4); }

        // Sample sizes.
        std::vector<uint32_t> sizes;
        if (const Box* stsz = Find(st, "stsz"))
        {
            auto d = Payload(*stsz);
            uint32_t fixed = BE32(&d[4]), n = BE32(&d[8]);
            for (uint32_t i = 0; i < n; ++i) sizes.push_back(fixed ? fixed : BE32(&d[12 + 4 * i]));
        }
        // Chunk offsets.
        std::vector<uint64_t> chunks;
        if (const Box* stco = Find(st, "stco")) { auto d = Payload(*stco); uint32_t n = BE32(&d[4]); for (uint32_t i = 0; i < n; ++i) chunks.push_back(BE32(&d[8 + 4 * i])); }
        if (const Box* co64 = Find(st, "co64")) { auto d = Payload(*co64); uint32_t n = BE32(&d[4]); for (uint32_t i = 0; i < n; ++i) chunks.push_back(BE64(&d[8 + 8 * i])); }
        // Samples per chunk.
        struct Run { uint32_t first, per; };
        std::vector<Run> runs;
        if (const Box* stsc = Find(st, "stsc")) { auto d = Payload(*stsc); uint32_t n = BE32(&d[4]); for (uint32_t i = 0; i < n; ++i) runs.push_back({BE32(&d[8 + 12 * i]), BE32(&d[12 + 12 * i])}); }

        // Walk every sample's byte range.
        uint64_t s = 0, outOfFile = 0, outOfMdat = 0, zero = 0, firstBad = UINT64_MAX;
        for (size_t c = 0; c < chunks.size() && s < sizes.size(); ++c)
        {
            uint32_t per = 0;
            for (auto& r : runs) if (r.first <= c + 1) per = r.per;
            uint64_t off = chunks[c];
            for (uint32_t k = 0; k < per && s < sizes.size(); ++k, ++s)
            {
                const uint64_t endb = off + sizes[s];
                if (sizes[s] == 0) ++zero;
                if (endb > g_size) { ++outOfFile; firstBad = std::min(firstBad, s); }
                else if (mdatEnd && (off < mdatStart || endb > mdatEnd)) { ++outOfMdat; firstBad = std::min(firstBad, s); }
                off = endb;
            }
        }
        // Frame timing (stts): constant frame rate has one entry.
        if (const Box* stts = Find(st, "stts"))
        {
            auto d = Payload(*stts);
            uint32_t n = BE32(&d[4]);
            printf("  timing: %u stts entr%s:", n, n == 1 ? "y" : "ies");
            for (uint32_t i = 0; i < std::min<uint32_t>(n, 6); ++i)
                printf(" [%u frames x %u]", BE32(&d[8 + 8 * i]), BE32(&d[12 + 8 * i]));
            printf(n > 6 ? " ...\n" : "\n");
        }
        if (handler == "vide")
        {
            // Keyframes.
            std::vector<uint32_t> sync;
            if (const Box* stss = Find(st, "stss")) { auto d = Payload(*stss); uint32_t n = BE32(&d[4]); for (uint32_t i = 0; i < n; ++i) sync.push_back(BE32(&d[8 + 4 * i])); }
            printf("  keyframes: %zu", sync.size());
            for (size_t i = 0; i < std::min<size_t>(sync.size(), 8); ++i) printf(" #%u", sync[i]);
            printf("%s\n", sync.size() > 8 ? " ..." : "");
            if (Find(st, "ctts")) printf("  has ctts (frames stored out of display order, i.e. B-frames)\n");

            // Parse every frame's NAL units (4-byte length prefixes) and check they exactly fill the frame.
            uint64_t sIdx = 0, badFrames = 0, forbidden = 0;
            int nalTypes[64] = {};
            std::vector<unsigned char> buf;
            for (size_t c = 0; c < chunks.size() && sIdx < sizes.size(); ++c)
            {
                uint32_t per = 0;
                for (auto& r : runs) if (r.first <= c + 1) per = r.per;
                uint64_t off = chunks[c];
                for (uint32_t k = 0; k < per && sIdx < sizes.size(); ++k, ++sIdx)
                {
                    buf.resize(sizes[sIdx]);
                    bool ok = ReadAt(off, buf.data(), buf.size());
                    size_t p = 0;
                    while (ok && p + 4 <= buf.size())
                    {
                        uint32_t len = BE32(&buf[p]);
                        if (len == 0 || p + 4 + len > buf.size()) { ok = false; break; }
                        unsigned char h0 = buf[p + 4];
                        if (h0 & 0x80) ++forbidden;
                        ++nalTypes[(h0 >> 1) & 63];
                        p += 4 + len;
                    }
                    if (!ok || p != buf.size())
                    {
                        if (badFrames < 10) printf("  !! frame #%llu (%.2f s): NAL units do not fit the frame (%u bytes)\n", (unsigned long long)(sIdx + 1), (sIdx) / 24.0, sizes[sIdx]);
                        ++badFrames;
                    }
                    off += sizes[sIdx];
                }
            }
            printf("  frame check: %llu of %zu frames malformed, %llu NAL units with the forbidden bit set\n",
                (unsigned long long)badFrames, sizes.size(), (unsigned long long)forbidden);
            printf("  NAL types:");
            for (int i = 0; i < 64; ++i) if (nalTypes[i]) printf(" %d:%d", i, nalTypes[i]);
            printf("   (19/20 = IDR keyframe, 21 = CRA, 0/1 = normal frames, 32-34 = VPS/SPS/PPS, 39/40 = SEI)\n");
            if (badFrames || forbidden) ++problems;

            // Frame size statistics: a run of tiny frames can mean dropped/blank frames from the camera.
            std::vector<uint32_t> sorted(sizes);
            std::sort(sorted.begin(), sorted.end());
            if (!sorted.empty())
                printf("  frame sizes: min %u, median %u, max %u bytes\n", sorted.front(), sorted[sorted.size() / 2], sorted.back());
        }
        const double secs = ts ? double(dur) / ts : 0.0;
        printf("track '%s' codec '%s': %zu frames/samples, %.2f s (%.3f per s)\n", handler.c_str(), codec.c_str(),
            sizes.size(), secs, secs > 0 ? sizes.size() / secs : 0.0);
        if (s < sizes.size()) { printf("  !! only %llu of %zu samples have a chunk position\n", (unsigned long long)s, sizes.size()); ++problems; }
        if (outOfFile) { printf("  !! %llu samples point PAST THE END OF THE FILE (first bad sample #%llu)\n", (unsigned long long)outOfFile, (unsigned long long)firstBad); ++problems; }
        if (outOfMdat) { printf("  !! %llu samples lie outside the media data box\n", (unsigned long long)outOfMdat); ++problems; }
        if (zero) { printf("  !! %llu samples have size 0\n", (unsigned long long)zero); ++problems; }
    }
    printf(problems ? "RESULT: index and data DO NOT match - see lines marked !!\n" : "RESULT: structure looks consistent\n");
    return 0;
}
