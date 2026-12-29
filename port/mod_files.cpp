/* Mods and the game's copies on the disk cache.
 * The game keeps unpacked copies of about 2800 of its files in /dev_hdd1/<x>/<key>, where the key is computed from the file's name alone,
 * and takes a copy before it looks into its archives. A mod that changes such a file (the parts a car can have, most vehicles) then has no
 * effect, or half of one. So a file whose contents in the mod archive (PS3_FILE_SWAP) are not those of the installed one gets a name of its
 * own for the key, with a number made from its contents: the old copy does not fit it, stays where it is and serves again without the mod.
 * MSA_MOD_FILES=0: as before. */
#include "ppu_recomp.h"
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#if (defined(__linux__) || defined(PS3_MINGW))
extern "C" uint8_t* vm_base;
extern "C" int stbi_zlib_decode_buffer(char* obuffer, int olen, const char* ibuffer, int ilen);

namespace {
typedef std::unordered_map<std::string, uint32_t> file_sums;        /* name in small letters, without the first slash -> its contents */

uint64_t be(const uint8_t* p, int n) { uint64_t v = 0; while (n--) v = v << 8 | *p++; return v; }

/* The names in a PSARC archive and a sum of each file as it is stored. False: not such an archive. */
bool read_archive(const char* path, file_sums& out)
{
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    std::vector<uint8_t> d;
    if (!fseek(f, 0, SEEK_END)) { const long n = ftell(f); if (n > 32 && n < (1l << 31)) { d.resize((size_t)n); rewind(f); if (fread(d.data(), 1, d.size(), f) != d.size()) d.clear(); } }
    fclose(f);
    if (d.size() < 32 || memcmp(d.data(), "PSAR", 4) || memcmp(d.data() + 8, "zlib", 4) || be(&d[16], 4) != 30) return false;
    const uint64_t toc = be(&d[12], 4), files = be(&d[20], 4), block = be(&d[24], 4);
    const int w = block <= 65536 ? 2 : 3;
    if (!block || !files || toc > d.size() || 32 + 30 * files > toc) return false;
    const uint8_t* const sizes = &d[32 + 30 * files]; const uint64_t n_sizes = (toc - 32 - 30 * files) / w;
    std::vector<std::string> names;
    for (uint64_t i = 0; i < files; i++) {
        const uint8_t* const row = &d[32 + 30 * i];
        uint64_t k = be(row + 16, 4), left = be(row + 20, 5), at = be(row + 25, 5), sum = 0xCBF29CE484222325ull ^ left;
        std::string text;
        for (; left; k++) {
            if (k >= n_sizes) return false;
            const uint64_t want = left < block ? left : block, stored = be(sizes + w * k, w), n = stored ? stored : want;
            if (at + n > d.size()) return false;
            if (!i) {                                                /* the first file is the list of names */
                std::vector<char> o(want);
                if (n != want || d[at] == 0x78) { if (stbi_zlib_decode_buffer(o.data(), (int)want, (const char*)&d[at], (int)n) != (int)want) return false; }
                else memcpy(o.data(), &d[at], want);
                text.append(o.data(), want);
            } else {
                uint64_t j = 0, v;
                for (; j + 8 <= n; j += 8) { memcpy(&v, &d[at + j], 8); sum = (sum ^ v) * 0x9E3779B97F4A7C15ull; sum ^= sum >> 29; }
                for (; j < n; j++) sum = (sum ^ d[at + j]) * 0x100000001B3ull;
            }
            at += n; left -= want;
        }
        if (!i) {
            for (size_t a = 0; a <= text.size();) { size_t b = text.find('\n', a); if (b == std::string::npos) b = text.size(); names.push_back(text.substr(a, b - a)); a = b + 1; }
            continue;
        }
        if (i > names.size()) return false;
        std::string s = names[i - 1];
        if (!s.empty() && s[0] == '/') s.erase(0, 1);
        for (char& c : s) c = (char)tolower((unsigned char)c);
        out[s] = (uint32_t)(sum ^ sum >> 32);
    }
    return true;
}

file_sums changed_files()
{
    file_sums now, was;
    const char* const off = getenv("MSA_MOD_FILES"); const char* const swap = getenv("PS3_FILE_SWAP"); const char* const eq = swap ? strchr(swap, '=') : nullptr;
    if ((off && !strcmp(off, "0")) || !eq || !eq[1]) return now;
    if (!read_archive(eq + 1, now)) { fprintf(stderr, "[mods] '%s' cannot be read here: old copies of its files may be used\n", eq + 1); now.clear(); return now; }
    const char* const root = getenv("PS3_HDD0_ROOT");
    if (root && !strncmp(swap, "/dev_hdd0/", 10)) read_archive((std::string(root) + "/" + std::string(swap + 10, eq)).c_str(), was);
    for (const auto& f : was) { const auto it = now.find(f.first); if (it != now.end() && it->second == f.second) now.erase(it); }
    fprintf(stderr, "[mods] %zu files differ from the installed game: their old copies on the disk cache are not used\n", now.size());
    return now;
}
}

/* strlwr(text). At 0x555EF8 the game makes the key of a copy: a name of its own on the stack, 128 bytes, still with either kind of slash. */
extern "C" void __real__Z13func_006F7B88P11ppu_context(ppu_context*);
extern "C" void __wrap__Z13func_006F7B88P11ppu_context(ppu_context* ctx)
{
    const uint32_t from = (uint32_t)ctx->lr; uint8_t* const text = vm_base + (uint32_t)ctx->gpr[3];
    __real__Z13func_006F7B88P11ppu_context(ctx);
    if (from != 0x00555F00u) return;
    static const file_sums changed = changed_files();
    if (changed.empty()) return;
    std::string s((const char*)text, strnlen((const char*)text, 127));
    for (char& c : s) if (c == '\\') c = '/';
    const auto it = changed.find(s);
    if (it == changed.end() || s.size() < 8) return;
    char number[9]; snprintf(number, sizeof number, "%08x", it->second);
    memcpy(text, number, 8);
}
#endif
