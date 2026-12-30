#pragma once
// The x87 FPU for generated code. Registers hold real 80-bit extended values;
// loads from float/double/int are exact, and stores and arithmetic round as
// the control word says (rounding control and precision control), so results
// match the original hardware (and Unicorn) bit for bit. The game uses x87
// mainly to return float/double values in ST0 (the i386 ABI) and for 64-bit
// integer conversions, so speed does not matter here.
#include <cstdint>

namespace scimitar {

// An 80-bit extended value: sign and 15-bit exponent in `se`, explicit 64-bit
// significand in `mant`.
struct F80 {
    uint64_t mant = 0;
    uint16_t se = 0;
};

struct X87 {
    F80 r[8];             // physical registers
    uint32_t top = 0;     // ST(i) is r[(top + i) & 7]
    uint8_t valid = 0;    // bit per physical register: holds a value (tag != empty)
    uint16_t cw = 0x037f; // control word: all exceptions masked, extended, nearest
    uint16_t sw = 0;      // status word's condition codes C0-C3 (TOP is `top`)
};

namespace x87 {

// Conversions in (exact).
F80 from_f32(uint32_t bits);
F80 from_f64(uint64_t bits);
F80 from_int(int64_t v);
constexpr F80 kZero{0, 0};
constexpr F80 kOne{0x8000000000000000ull, 0x3fff};

// Conversions out, rounded by the control word's rounding control.
uint32_t to_f32(const X87& s, F80 v);
uint64_t to_f64(const X87& s, F80 v);
// To a `bits`-wide integer (16, 32, 64), rounding by the control word or, for
// fisttp, truncating. Out of range and NaN give the "integer indefinite"
// (only the sign bit set).
int64_t to_int(const X87& s, F80 v, int bits, bool truncate);

// Arithmetic, rounded to the control word's precision and rounding control.
F80 add(const X87& s, F80 a, F80 b);
F80 sub(const X87& s, F80 a, F80 b);
F80 mul(const X87& s, F80 a, F80 b);
F80 div(const X87& s, F80 a, F80 b);
// Precision control is not applied to these (MSVC code calls them through
// its CRT, which never relies on that): sqrt, the transcendental instructions
// and fprem compute in double precision on the host; frndint and fscale are exact.
F80 sqrt(const X87& s, F80 a);
F80 rndint(const X87& s, F80 a);
F80 scale(F80 a, F80 b);       // a * 2^trunc(b)
F80 prem(X87& s, F80 a, F80 b, bool ieee);  // fprem (ieee: fprem1), sets C0-C3
F80 f2xm1(F80 a);
F80 yl2x(F80 y, F80 x);        // y * log2(x)
F80 patan(F80 y, F80 x);       // atan2(y, x)
F80 tan(F80 a);
F80 sin(F80 a);
F80 cos(F80 a);
// fldpi, fldl2e, fldl2t, fldlg2, fldln2 (rounded to nearest).
constexpr F80 kPi{0xc90fdaa22168c235ull, 0x4000};
constexpr F80 kL2e{0xb8aa3b295c17f0bcull, 0x3fff};
constexpr F80 kL2t{0xd49a784bcd1b8afeull, 0x4000};
constexpr F80 kLg2{0x9a209a84fbcff799ull, 0x3ffd};
constexpr F80 kLn2{0xb17217f7d1cf79acull, 0x3ffe};

// Comparison: -1 a < b, 0 equal, 1 a > b, 2 unordered (a NaN operand).
int compare(F80 a, F80 b);
// fcom & co.: C3, C2, C0 from a comparison (C1 cleared).
inline void set_compare(X87& s, int r) {
    static const uint16_t kCC[4] = {0x4000, 0x0000, 0x4500, 0x0100};  // =, >, unordered, <
    s.sw = (uint16_t)((s.sw & ~0x4700u) | kCC[r == 0 ? 0 : r == 1 ? 1 : r == 2 ? 2 : 3]);
}
// fxam: the class of ST0 in C3, C2, C0 and its sign in C1.
void examine(X87& s);
// The status word as fnstsw stores it.
inline uint16_t status(const X87& s) { return (uint16_t)((s.sw & ~0x3800u) | (s.top & 7) << 11); }
// fninit.
inline void init(X87& s) {
    s.top = 0;
    s.valid = 0;
    s.cw = 0x037f;
    s.sw = 0;
}
// fnstenv/fldenv (the 28-byte protected-mode environment) and fsave/frstor
// (environment plus the eight registers, 108 bytes) at host address `p`.
void store_env(const X87& s, uint8_t* p);
void load_env(X87& s, const uint8_t* p);
void save(X87& s, uint8_t* p);
void restore(X87& s, const uint8_t* p);

inline F80 chs(F80 a) { return {a.mant, (uint16_t)(a.se ^ 0x8000)}; }
inline F80 abs(F80 a) { return {a.mant, (uint16_t)(a.se & 0x7fff)}; }

// Test harnesses compare against Unicorn, whose QEMU base differs from x86
// hardware in two places: 32/64-bit fisttp of an out-of-range value saturates
// instead of storing the integer indefinite, and converting a signalling NaN
// (loads from float/double, stores to them) does not quiet it. When enabled, this runtime does the same (tests only; the
// default is the hardware behaviour).
void set_qemu_compat(bool on);

// The value an empty register reads as (stack underflow, masked): the
// default quiet NaN.
constexpr F80 kIndefinite{0xc000000000000000ull, 0xffff};

inline F80& st(X87& s, int i) { return s.r[(s.top + i) & 7]; }
inline F80 get(const X87& s, int i) {
    const uint32_t p = (s.top + i) & 7;
    return s.valid >> p & 1 ? s.r[p] : kIndefinite;
}
inline void set(X87& s, int i, F80 v) {
    const uint32_t p = (s.top + i) & 7;
    s.r[p] = v;
    s.valid |= 1u << p;
}
inline void push(X87& s, F80 v) {
    s.top = (s.top - 1) & 7;
    s.r[s.top] = v;
    s.valid |= 1u << s.top;
}
inline void pop(X87& s) {
    s.valid &= ~(1u << s.top);
    s.top = (s.top + 1) & 7;
}

// MMX registers alias the x87 registers: mmN is the significand of physical
// register N. Writing one sets its exponent field to all ones, and every MMX
// instruction sets TOP to 0 and marks all registers in use; emms empties them.
inline uint64_t mm(X87& s, int n) {
    s.top = 0;
    s.valid = 0xff;
    return s.r[n].mant;
}
inline void set_mm(X87& s, int n, uint64_t v) {
    s.top = 0;
    s.valid = 0xff;
    s.r[n] = {v, 0xffff};
}
inline void emms(X87& s) { s.valid = 0; }

// ---- values in locals ----
// Straight-line x87 code keeps the stack in local variables of type V (F80
// without padding, so that it stays in two registers). The game computes in 53
// bits rounding toward zero, which needs integers only: the extra bits are
// dropped. Those cases are inline; anything else goes through the functions
// above, which stay the reference (tests/x87/x87_fast_test.cpp).
struct V {
    uint64_t mant;
    uint64_t se;  // bits 0-15
};
inline V to_v(F80 a) { return {a.mant, a.se}; }
inline F80 of_v(V a) { return {a.mant, (uint16_t)a.se}; }
constexpr V kIndefiniteV{0xc000000000000000ull, 0xffff};

#define SCIMITAR_LIKELY(x) __builtin_expect(!!(x), 1)
#define SCIMITAR_X87_SLOW __attribute__((noinline, cold))
SCIMITAR_X87_SLOW V add_v_slow(const X87& s, V a, V b);
SCIMITAR_X87_SLOW V sub_v_slow(const X87& s, V a, V b);
SCIMITAR_X87_SLOW V mul_v_slow(const X87& s, V a, V b);
SCIMITAR_X87_SLOW V div_v_slow(const X87& s, V a, V b);
SCIMITAR_X87_SLOW V from_f32_v_slow(uint32_t bits);
SCIMITAR_X87_SLOW V from_f64_v_slow(uint64_t bits);
SCIMITAR_X87_SLOW uint32_t to_f32_v_slow(const X87& s, V a);
SCIMITAR_X87_SLOW uint64_t to_f64_v_slow(const X87& s, V a);
SCIMITAR_X87_SLOW int64_t to_int_v_slow(const X87& s, V a, int bits, bool truncate);
SCIMITAR_X87_SLOW int compare_v_slow(V a, V b);

// Rounding control toward zero; with 53-bit precision.
inline bool chops(uint16_t cw) { return (cw & 0xc00) == 0xc00; }
inline bool chops53(uint16_t cw) { return (cw & 0xf00) == 0xe00; }
constexpr uint64_t kKeep53 = ~0x7ffull;
// A nonzero number (not an infinity, NaN, denormal), or a zero.
inline bool normal(V a) { return (int64_t)a.mant < 0 && (a.se & 0x7fff) - 1 < 0x7ffe; }
inline bool is_zero(V a) { return (a.mant | (a.se & 0x7fff)) == 0; }

inline V from_f32_v(uint32_t b) {
    const uint32_t e = b >> 23 & 0xff;
    if (SCIMITAR_LIKELY(e - 1 < 254))
        return {(uint64_t)(b | 0x800000u) << 40, (b >> 16 & 0x8000u) | (e + (16383 - 127))};
    if (SCIMITAR_LIKELY((b << 1) == 0)) return {0, b >> 16};
    return from_f32_v_slow(b);
}
inline V from_f64_v(uint64_t b) {
    const uint64_t e = b >> 52 & 0x7ff;
    if (SCIMITAR_LIKELY(e - 1 < 2046))
        return {(b | 1ull << 52) << 11, (b >> 48 & 0x8000u) | (e + (16383 - 1023))};
    if (SCIMITAR_LIKELY((b << 1) == 0)) return {0, b >> 48};
    return from_f64_v_slow(b);
}
inline V from_int_v(int64_t v) {
    if (v == 0) return {0, 0};
    const uint64_t m = v < 0 ? 0 - (uint64_t)v : (uint64_t)v;
    const int z = __builtin_clzll(m);
    return {m << z, (uint64_t)(v < 0 ? 0x8000 : 0) | (uint64_t)(16383 + 63 - z)};
}
inline uint32_t to_f32_v(const X87& s, V a) {
    const uint64_t e = (a.se & 0x7fff) - (16383 - 127);
    if (SCIMITAR_LIKELY(e - 1 < 254 && (int64_t)a.mant < 0 && (chops(s.cw) || !(a.mant << 24))))
        return (uint32_t)((a.se & 0x8000) << 16 | e << 23 | (a.mant >> 40 & 0x7fffff));
    if (SCIMITAR_LIKELY(is_zero(a))) return (uint32_t)a.se << 16;
    return to_f32_v_slow(s, a);
}
inline uint64_t to_f64_v(const X87& s, V a) {
    const uint64_t e = (a.se & 0x7fff) - (16383 - 1023);
    if (SCIMITAR_LIKELY(e - 1 < 2046 && (int64_t)a.mant < 0 && (chops(s.cw) || !(a.mant << 53))))
        return (a.se & 0x8000) << 48 | e << 52 | (a.mant >> 11 & 0xfffffffffffffull);
    if (SCIMITAR_LIKELY(is_zero(a))) return a.se << 48;
    return to_f64_v_slow(s, a);
}
inline int64_t to_int_v(const X87& s, V a, int bits, bool truncate) {
    const uint64_t e = (a.se & 0x7fff) - 16383;  // |a| in [2^e, 2^(e+1))
    if (SCIMITAR_LIKELY(e < (uint64_t)(bits - 1) && (int64_t)a.mant < 0 && (truncate || chops(s.cw)))) {
        const int64_t m = (int64_t)(a.mant >> (63 - e));
        return a.se & 0x8000 ? -m : m;
    }
    if (is_zero(a) || ((int64_t)e < 0 && (int64_t)a.mant < 0 && (truncate || chops(s.cw)))) return 0;
    return to_int_v_slow(s, a, bits, truncate);
}

inline V mul_v(const X87& s, V a, V b) {
    const uint64_t e = (a.se & 0x7fff) + (b.se & 0x7fff) - 16383, sign = (a.se ^ b.se) & 0x8000;
    if (SCIMITAR_LIKELY(normal(a) && normal(b) && e - 1 < 0x7ffc && chops53(s.cw))) {
        const uint64_t hi = (uint64_t)((unsigned __int128)a.mant * b.mant >> 64);
        const uint64_t up = hi >> 63;  // product in [2, 4)
        return {(hi << (up ^ 1)) & kKeep53, sign | (e + up)};
    }
    if ((is_zero(a) && (is_zero(b) || normal(b))) || (is_zero(b) && normal(a))) return {0, sign};
    return mul_v_slow(s, a, b);
}
inline V add_v(const X87& s, V a, V b) {
    uint64_t ea = a.se & 0x7fff, eb = b.se & 0x7fff;
    if (SCIMITAR_LIKELY((int64_t)(a.mant & b.mant) < 0 && ea - 65 < 0x7ff0 - 65 && eb - 65 < 0x7ff0 - 65 &&
                        !((a.mant | b.mant) & 0x7ff) && chops53(s.cw))) {
        // x is the larger in magnitude (by exponent, then significand).
        const bool swap = ea < eb || (ea == eb && a.mant < b.mant);
        const uint64_t mx = swap ? b.mant : a.mant, my = swap ? a.mant : b.mant;
        const uint64_t ex = swap ? eb : ea, ey = swap ? ea : eb;
        const uint64_t sign = (swap ? b.se : a.se) & 0x8000;
        const uint64_t d = ex - ey, sh = d < 63 ? d : 63;
        const uint64_t y = my >> sh;
        if (!((a.se ^ b.se) & 0x8000)) {
            const uint64_t r = mx + y, carry = r < mx;
            return {(carry ? r >> 1 | 1ull << 63 : r) & kKeep53, sign | (ex + carry)};
        }
        // Dropping bits of a difference: what was shifted out of y borrows one.
        const uint64_t r = mx - y - (y << sh != my);
        if (SCIMITAR_LIKELY(r)) {
            const int z = __builtin_clzll(r);
            return {(r << z) & kKeep53, sign | (ex - (uint64_t)z)};
        }
        return {0, 0};  // x - x is +0 but when rounding down
    }
    if (is_zero(a) && normal(b) && !(b.mant & 0x7ff) && chops53(s.cw)) return b;
    if (is_zero(b) && normal(a) && !(a.mant & 0x7ff) && chops53(s.cw)) return a;
    return add_v_slow(s, a, b);
}
inline V chs_v(V a) { return {a.mant, a.se ^ 0x8000}; }
inline V abs_v(V a) { return {a.mant, a.se & 0x7fff}; }
inline V sub_v(const X87& s, V a, V b) {
    if (SCIMITAR_LIKELY((b.se & 0x7fff) != 0x7fff)) return add_v(s, a, chs_v(b));
    return sub_v_slow(s, a, b);  // a NaN operand keeps its sign
}
inline V div_v(const X87& s, V a, V b) {
    const uint64_t e = (a.se & 0x7fff) - (b.se & 0x7fff) + 16383, sign = (a.se ^ b.se) & 0x8000;
    if (SCIMITAR_LIKELY(normal(a) && normal(b) &&
                        e - 2 < 0x7ff0 && !((a.mant | b.mant) & 0x7ff) && chops53(s.cw))) {
        // The host's quotient is within one unit of the truncated one.
        const uint64_t ma = a.mant >> 11, mb = b.mant >> 11;  // [2^52, 2^53)
        const uint64_t less = ma < mb;                         // quotient in [1/2, 1)
        double x, y;
        const uint64_t bx = (1023ull + less) << 52 | (ma & 0xfffffffffffffull), by = 1023ull << 52 | (mb & 0xfffffffffffffull);
        __builtin_memcpy(&x, &bx, 8), __builtin_memcpy(&y, &by, 8);
        const double q = x / y, rem = __builtin_fma(-q, y, x);
        uint64_t bq;
        __builtin_memcpy(&bq, &q, 8);
        bq -= rem < 0;
        // (q was at least 1: x / y rounds below 1 only when it is below.)
        return {1ull << 63 | bq << 11, sign | (e - less + (bq >> 52) - 1023)};
    }
    if (is_zero(a) && normal(b)) return {0, sign};
    return div_v_slow(s, a, b);
}
inline int compare_v(V a, V b) {
    if (SCIMITAR_LIKELY((normal(a) || is_zero(a)) && (normal(b) || is_zero(b)))) {
        if (!(a.mant | b.mant)) return 0;
        const bool na = a.se & 0x8000, nb = b.se & 0x8000;
        if (!a.mant) return nb ? 1 : -1;
        if (!b.mant) return na ? -1 : 1;
        if (na != nb) return na ? -1 : 1;
        const uint64_t ea = a.se & 0x7fff, eb = b.se & 0x7fff;
        const int m = ea != eb ? (ea < eb ? -1 : 1) : a.mant == b.mant ? 0 : a.mant < b.mant ? -1 : 1;
        return na ? -m : m;
    }
    return compare_v_slow(a, b);
}

// The registers of a run (recomp/src/emit.cpp): physical register `p` (mod 8).
inline V load(const X87& s, uint32_t p) {
    p &= 7;
    return s.valid >> p & 1 ? to_v(s.r[p]) : kIndefiniteV;
}
inline void store(X87& s, uint32_t p, V v) { s.r[p & 7] = of_v(v); }
// The end of a run: the new TOP, and the registers it filled and emptied (bits
// relative to `base`, TOP where it began).
inline void finish(X87& s, uint32_t top, uint32_t base, uint32_t set, uint32_t clear) {
    auto at = [&](uint32_t m) { return (m << (base & 7) | m << (base & 7) >> 8) & 0xff; };
    s.valid = (uint8_t)((s.valid & ~at(clear)) | at(set));
    s.top = top & 7;
}
inline uint16_t status_at(const X87& s, uint32_t top) { return (uint16_t)((s.sw & ~0x3800u) | (top & 7) << 11); }

}  // namespace x87
}  // namespace scimitar
