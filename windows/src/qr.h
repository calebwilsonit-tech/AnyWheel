// Minimal QR code encoder (Model 2, byte mode, error correction level M, versions 1-20).
// Written for AnyWheel to show the Android download link; follows ISO/IEC 18004.
#pragma once
#include <vector>
#include <string>
#include <cstdint>
#include <cstdlib>
#include <algorithm>

namespace qr {

static const int8_t ECC_PER_BLOCK_M[21] = { -1, 10, 16, 26, 18, 24, 16, 18, 22, 22, 26, 30, 22, 22, 24, 24, 28, 28, 26, 26, 26 };
static const int8_t NUM_BLOCKS_M[21]    = { -1,  1,  1,  1,  2,  2,  4,  4,  4,  5,  5,  5,  8,  9,  9, 10, 10, 11, 13, 14, 16 };

struct Code {
    int size = 0;
    std::vector<std::vector<bool>> mod;   // [y][x], true = dark
    bool at(int x, int y) const { return mod[y][x]; }
};

namespace detail {
inline int RawModules(int ver) {
    int r = (16 * ver + 128) * ver + 64;
    if (ver >= 2) { int n = ver / 7 + 2; r -= (25 * n - 10) * n - 55; if (ver >= 7) r -= 36; }
    return r;
}
inline int DataCodewords(int ver) { return RawModules(ver) / 8 - ECC_PER_BLOCK_M[ver] * NUM_BLOCKS_M[ver]; }
inline uint8_t GfMul(uint8_t x, uint8_t y) {
    int z = 0;
    for (int i = 7; i >= 0; i--) { z = (z << 1) ^ ((z >> 7) * 0x11D); z ^= ((y >> i) & 1) * x; }
    return (uint8_t)z;
}
inline std::vector<uint8_t> RsDivisor(int deg) {
    std::vector<uint8_t> r(deg, 0); r[deg - 1] = 1; uint8_t root = 1;
    for (int i = 0; i < deg; i++) {
        for (int j = 0; j < deg; j++) { r[j] = GfMul(r[j], root); if (j + 1 < deg) r[j] ^= r[j + 1]; }
        root = GfMul(root, 0x02);
    }
    return r;
}
inline std::vector<uint8_t> RsRemainder(const std::vector<uint8_t>& data, const std::vector<uint8_t>& div) {
    std::vector<uint8_t> r(div.size(), 0);
    for (uint8_t b : data) {
        uint8_t f = b ^ r[0]; r.erase(r.begin()); r.push_back(0);
        for (size_t i = 0; i < r.size(); i++) r[i] ^= GfMul(div[i], f);
    }
    return r;
}

struct Builder {
    int ver, size; std::vector<std::vector<bool>> m, fn;
    explicit Builder(int v) : ver(v), size(v * 4 + 17), m(size, std::vector<bool>(size)), fn(size, std::vector<bool>(size)) {}
    void Set(int x, int y, bool dark) { m[y][x] = dark; fn[y][x] = true; }
    void Finder(int cx, int cy) {
        for (int dy = -4; dy <= 4; dy++) for (int dx = -4; dx <= 4; dx++) {
            int d = std::max(std::abs(dx), std::abs(dy)), x = cx + dx, y = cy + dy;
            if (x >= 0 && x < size && y >= 0 && y < size) Set(x, y, d != 2 && d != 4);
        }
    }
    void Align(int cx, int cy) { for (int dy = -2; dy <= 2; dy++) for (int dx = -2; dx <= 2; dx++) Set(cx + dx, cy + dy, std::max(std::abs(dx), std::abs(dy)) != 1); }
    std::vector<int> AlignPos() {
        if (ver == 1) return {};
        int n = ver / 7 + 2, step = (ver * 4 + n * 2 + 1) / (n * 2 - 2) * 2;
        std::vector<int> r; for (int i = 0, pos = size - 7; i < n - 1; i++, pos -= step) r.insert(r.begin(), pos);
        r.insert(r.begin(), 6); return r;
    }
    void Format(int mask) {
        int data = (0 /*M*/ << 3) | mask, rem = data;
        for (int i = 0; i < 10; i++) rem = (rem << 1) ^ ((rem >> 9) * 0x537);
        int bits = ((data << 10) | rem) ^ 0x5412;
        auto bit = [&](int i) { return ((bits >> i) & 1) != 0; };
        for (int i = 0; i <= 5; i++) Set(8, i, bit(i));
        Set(8, 7, bit(6)); Set(8, 8, bit(7)); Set(7, 8, bit(8));
        for (int i = 9; i < 15; i++) Set(14 - i, 8, bit(i));
        for (int i = 0; i < 8; i++) Set(size - 1 - i, 8, bit(i));
        for (int i = 8; i < 15; i++) Set(8, size - 15 + i, bit(i));
        Set(8, size - 8, true);
    }
    void Version() {
        if (ver < 7) return;
        int rem = ver; for (int i = 0; i < 12; i++) rem = (rem << 1) ^ ((rem >> 11) * 0x1F25);
        long bits = ((long)ver << 12) | rem;
        for (int i = 0; i < 18; i++) { bool b = ((bits >> i) & 1) != 0; int a = size - 11 + i % 3, c = i / 3; Set(a, c, b); Set(c, a, b); }
    }
    void FunctionPatterns() {
        for (int i = 0; i < size; i++) { Set(6, i, i % 2 == 0); Set(i, 6, i % 2 == 0); }
        Finder(3, 3); Finder(size - 4, 3); Finder(3, size - 4);
        auto ap = AlignPos(); int n = (int)ap.size();
        for (int i = 0; i < n; i++) for (int j = 0; j < n; j++)
            if (!((i == 0 && j == 0) || (i == 0 && j == n - 1) || (i == n - 1 && j == 0))) Align(ap[i], ap[j]);
        Format(0); Version();
    }
    void Codewords(const std::vector<uint8_t>& data) {
        size_t i = 0;
        for (int right = size - 1; right >= 1; right -= 2) {
            if (right == 6) right = 5;
            for (int v = 0; v < size; v++) for (int j = 0; j < 2; j++) {
                int x = right - j; bool up = ((right + 1) & 2) == 0; int y = up ? size - 1 - v : v;
                if (!fn[y][x] && i < data.size() * 8) { m[y][x] = ((data[i >> 3] >> (7 - (i & 7))) & 1) != 0; i++; }
            }
        }
    }
    static bool MaskBit(int k, int x, int y) {
        switch (k) {
        case 0: return (x + y) % 2 == 0; case 1: return y % 2 == 0; case 2: return x % 3 == 0; case 3: return (x + y) % 3 == 0;
        case 4: return (x / 3 + y / 2) % 2 == 0; case 5: return x * y % 2 + x * y % 3 == 0;
        case 6: return (x * y % 2 + x * y % 3) % 2 == 0; default: return ((x + y) % 2 + x * y % 3) % 2 == 0;
        }
    }
    void ApplyMask(int k) { for (int y = 0; y < size; y++) for (int x = 0; x < size; x++) if (!fn[y][x] && MaskBit(k, x, y)) m[y][x] = !m[y][x]; }
    long Penalty() {   // rules 1 (runs), 2 (2x2 blocks) and 4 (balance)
        long p = 0; int dark = 0;
        for (int pass = 0; pass < 2; pass++) for (int a = 0; a < size; a++) {
            int run = 1;
            for (int b = 1; b < size; b++) {
                bool c = pass ? m[b][a] : m[a][b], pc = pass ? m[b - 1][a] : m[a][b - 1];
                if (c == pc) { run++; if (run == 5) p += 3; else if (run > 5) p++; } else run = 1;
            }
        }
        for (int y = 0; y + 1 < size; y++) for (int x = 0; x + 1 < size; x++) { bool c = m[y][x]; if (c == m[y][x + 1] && c == m[y + 1][x] && c == m[y + 1][x + 1]) p += 3; }
        for (auto& r : m) for (bool b : r) dark += b;
        int total = size * size; long k = (std::abs(dark * 20 - total * 10) + total - 1) / total - 1; p += k * 10;
        return p;
    }
};
} // namespace detail

// Returns an empty Code (size 0) if the text is too long.
inline Code Encode(const std::string& text) {
    using namespace detail;
    int ver = 1;
    for (; ver <= 20; ver++) {
        int ccBits = ver <= 9 ? 8 : 16;
        if (4 + ccBits + (int)text.size() * 8 <= DataCodewords(ver) * 8) break;
    }
    if (ver > 20) return Code();
    int ccBits = ver <= 9 ? 8 : 16, cap = DataCodewords(ver) * 8;
    std::vector<bool> bits;
    auto put = [&](uint32_t v, int n) { for (int i = n - 1; i >= 0; i--) bits.push_back(((v >> i) & 1) != 0); };
    put(0x4, 4); put((uint32_t)text.size(), ccBits);
    for (unsigned char c : text) put(c, 8);
    put(0, std::min(4, cap - (int)bits.size()));
    put(0, (8 - (int)bits.size() % 8) % 8);
    for (uint8_t pad = 0xEC; (int)bits.size() < cap; pad ^= 0xEC ^ 0x11) put(pad, 8);
    std::vector<uint8_t> data(bits.size() / 8, 0);
    for (size_t i = 0; i < bits.size(); i++) if (bits[i]) data[i >> 3] |= (uint8_t)(1 << (7 - (i & 7)));

    // split into blocks, add Reed-Solomon error correction, interleave
    int nb = NUM_BLOCKS_M[ver], ecl = ECC_PER_BLOCK_M[ver], raw = RawModules(ver) / 8;
    int nShort = nb - raw % nb, shortLen = raw / nb;
    auto div = RsDivisor(ecl);
    std::vector<std::vector<uint8_t>> blocks; size_t k = 0;
    for (int i = 0; i < nb; i++) {
        int len = shortLen - ecl + (i < nShort ? 0 : 1);
        std::vector<uint8_t> dat(data.begin() + k, data.begin() + k + len); k += len;
        auto ecc = RsRemainder(dat, div);
        if (i < nShort) dat.push_back(0);
        dat.insert(dat.end(), ecc.begin(), ecc.end()); blocks.push_back(dat);
    }
    std::vector<uint8_t> all;
    for (size_t i = 0; i < blocks[0].size(); i++) for (int j = 0; j < nb; j++)
        if ((int)i != shortLen - ecl || j >= nShort) all.push_back(blocks[j][i]);

    Builder b(ver); b.FunctionPatterns(); b.Codewords(all);
    int best = 0; long bestP = -1;
    for (int mk = 0; mk < 8; mk++) {
        b.ApplyMask(mk); b.Format(mk); long p = b.Penalty();
        if (bestP < 0 || p < bestP) { bestP = p; best = mk; }
        b.ApplyMask(mk);   // undo (XOR)
    }
    b.ApplyMask(best); b.Format(best);
    Code c; c.size = b.size; c.mod = b.m; return c;
}
} // namespace qr
