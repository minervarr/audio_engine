// ae::Requantizer (core/dsp/requantize.h): properties, not frozen bytes.
//
// dsp_null_test pins an implementation to a frozen copy of itself, which is the
// right tool for an optimisation and the wrong one here: the quantisers it pins
// (dither.h) are exactly what turned out not to round to the 16-bit grid. So
// this asserts what a word-length reduction MUST do, whatever the code looks
// like -- land on the grid, never be more than the stated error from the input,
// have no bias, linearise sub-LSB signals, keep channels apart, and be
// reproducible. Header-only and pure: links nothing.
#undef NDEBUG
#include "core/dsp/requantize.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

static int g_fail = 0, g_checks = 0;
#define CHECK(c, ...) do { ++g_checks; if (!(c)) { ++g_fail; \
    std::printf("FAIL %s:%d: ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

using ae::Requantizer;

static double toNorm(int32_t v) { return v * (1.0 / ae::kInt32Max); }   // EqProcessor::scaleToDouble

static void testOnGrid() {
    std::printf("[1] output sits on the N-bit grid, within the stated error\n");
    for (int bits : {16, 24}) {
        for (auto sh : {Requantizer::Shaping::Flat, Requantizer::Shaping::FirstOrder}) {
            Requantizer q;
            const int n = 200000;
            std::vector<double> in(n);
            std::vector<int32_t> out(n);
            for (int i = 0; i < n; i++) in[i] = 0.7 * std::sin(i * 0.01) + 0.2 * std::sin(i * 0.37);
            q.process(in.data(), out.data(), n, bits, 2, sh);
            const double step = (double)(1u << (bits - 1));
            const int shift = 32 - bits;
            double worst = 0;
            bool grid = true;
            for (int i = 0; i < n; i++) {
                if ((uint32_t)out[i] & ((1u << shift) - 1)) grid = false;
                const double err = (double)(out[i] >> shift) - in[i] * step;
                worst = std::fmax(worst, std::fabs(err));
            }
            CHECK(grid, "bits=%d: low %d bits must be zero", bits, shift);
            // flat: |dither| <= 1 + rounding 0.5; shaped adds feedback clamped at 2.
            const double bound = bits == 24 ? 0.5 + 1e-9
                               : (sh == Requantizer::Shaping::Flat ? 1.5 : 3.5) + 1e-9;
            CHECK(worst <= bound, "bits=%d shaping=%d worst error %.4f LSB > %.2f", bits, (int)sh, worst, bound);
        }
    }
}

static void testIdentity() {
    std::printf("[2] undithered depths are the identity on a left-justified source\n");
    Requantizer q;
    // 24-bit: no dither, so a 24-bit source goes through bit-exact.
    for (int32_t v : {0, 1, -1, 123456, -123456, 8388607, -8388608, 4000000}) {
        const int32_t src = (int32_t)((uint32_t)v << 8);
        const double x = toNorm(src);
        int32_t out = 0;
        q.process(&x, &out, 1, 24, 1);
        CHECK(out == src, "24-bit identity %d -> %d (want %d)", v, out >> 8, v);
    }
    // 32-bit: the exact inverse of scaleToDouble.
    for (int32_t v : {0, 1, -1, 2147483647, -2147483647, 123456789, -987654321}) {
        const double x = toNorm(v);
        int32_t out = 0;
        q.process(&x, &out, 1, 32, 1);
        CHECK(out == v, "32-bit identity %d -> %d", v, out);
    }
}

static void testUnityAndBias() {
    std::printf("[3] unity gain, no bias, and sub-LSB signals survive dither\n");
    // Many dither realisations of one value: the mean must be the value.
    for (auto sh : {Requantizer::Shaping::Flat, Requantizer::Shaping::FirstOrder}) {
        for (double lsb : {0.0, 0.3, 0.5, -0.3, 12345.0, 12345.3, -20000.7}) {
            Requantizer q;
            const int n = 400000;
            const double x = lsb / 32768.0;
            std::vector<double> in(n, x);
            std::vector<int32_t> out(n);
            q.process(in.data(), out.data(), n, 16, 1, sh);
            double mean = 0;
            for (int i = 0; i < n; i++) mean += (double)(out[i] >> 16);
            mean /= n;
            CHECK(std::fabs(mean - lsb) < 0.02,
                  "shaping=%d value %.1f LSB: mean %.4f (bias %.4f)", (int)sh, lsb, mean, mean - lsb);
        }
    }
    // The truncation this replaces, for the record: bias is about -0.5 LSB.
    double t = 0; const int n = 100000;
    for (int i = 0; i < n; i++) { const double v = 0.3 + 3.0 * std::sin(i * 0.05); t += std::floor(v) - v; }
    CHECK(t / n < -0.4, "reference: truncation bias %.3f should be ~ -0.5", t / n);
}

static void testSubLsbSine() {
    std::printf("[4] a 0.4-LSB sine is not erased (dither linearises)\n");
    Requantizer q;
    const int n = 1 << 18;
    std::vector<double> in(n);
    std::vector<int32_t> out(n);
    for (int i = 0; i < n; i++) in[i] = 0.4 * std::sin(2 * M_PI * 997.0 / 48000.0 * i) / 32768.0;
    q.process(in.data(), out.data(), n, 16, 1, Requantizer::Shaping::Flat);
    // Correlate the output with the input tone: must recover its amplitude.
    double c = 0, s = 0;
    for (int i = 0; i < n; i++) {
        const double v = (double)(out[i] >> 16);
        c += v * std::cos(2 * M_PI * 997.0 / 48000.0 * i);
        s += v * std::sin(2 * M_PI * 997.0 / 48000.0 * i);
    }
    const double amp = 2.0 * std::sqrt(c * c + s * s) / n;
    CHECK(std::fabs(amp - 0.4) < 0.02, "recovered tone amplitude %.4f LSB, want 0.4", amp);
}

static void testState() {
    std::printf("[5] reproducible, continuous across calls, channels independent\n");
    const int n = 20000;
    std::vector<double> in(n);
    for (int i = 0; i < n; i++) in[i] = 0.01 * std::sin(i * 0.03);
    for (auto sh : {Requantizer::Shaping::Flat, Requantizer::Shaping::FirstOrder}) {
        std::vector<int32_t> a(n), b(n), c(n);
        Requantizer q1, q2, q3;
        q1.process(in.data(), a.data(), n, 16, 2, sh);
        q2.process(in.data(), b.data(), n, 16, 2, sh);
        CHECK(a == b, "same input, fresh state: identical output");
        // Two calls == one call (the RNG and the feedback continue).
        q3.process(in.data(), c.data(), n / 2, 16, 2, sh);
        q3.process(in.data() + n / 2, c.data() + n / 2, n / 2, 16, 2, sh);
        CHECK(a == c, "split call must equal single call");
        // reset() returns to the initial state.
        q1.reset();
        std::vector<int32_t> d(n);
        q1.process(in.data(), d.data(), n, 16, 2, sh);
        CHECK(a == d, "reset() restores the initial state");
    }
    // Channel independence: R loud or silent must not change L at all.
    std::vector<double> quietR(n), loudR(n);
    std::vector<int32_t> o1(n), o2(n);
    for (int i = 0; i < n; i += 2) {
        quietR[i] = loudR[i] = 0.0;                 // L silent
        quietR[i + 1] = 0.0;
        loudR[i + 1] = 0.9 * std::sin(i * 0.01);    // R loud
    }
    Requantizer qa, qb;
    qa.process(quietR.data(), o1.data(), n, 16, 2, Requantizer::Shaping::FirstOrder);
    qb.process(loudR.data(), o2.data(), n, 16, 2, Requantizer::Shaping::FirstOrder);
    bool same = true;
    for (int i = 0; i < n; i += 2) if (o1[i] != o2[i]) same = false;
    CHECK(same, "left channel must not depend on the right channel's signal");
}

static void testEdges() {
    std::printf("[6] clamp, NaN, no runaway after clipping\n");
    Requantizer q;
    const double in[] = {2.0, -2.0, 1.0, -1.0, NAN, INFINITY, -INFINITY};
    int32_t out[7];
    q.process(in, out, 7, 16, 1, Requantizer::Shaping::Flat);
    CHECK((out[0] >> 16) == 32767 && (out[1] >> 16) == -32768, "over-range clamps to the grid ends");
    CHECK((out[2] >> 16) >= 32765 && (out[3] >> 16) <= -32766, "full scale stays full scale");
    CHECK(std::abs(out[4] >> 16) <= 1, "NaN gives silence (dither-level at most), got %d", out[4] >> 16);
    { double nn = NAN; int32_t o = 1; Requantizer r; r.process(&nn, &o, 1, 24, 1); CHECK(o == 0, "NaN at 24 bits is exactly 0"); }
    CHECK((out[5] >> 16) == 32767 && (out[6] >> 16) == -32768, "+-inf clamps");

    // A hard clip followed by silence: shaped noise must settle at once.
    std::vector<double> x(2000, 0.0);
    for (int i = 0; i < 50; i++) x[i] = 3.0;        // far over range
    std::vector<int32_t> y(x.size());
    Requantizer s;
    s.process(x.data(), y.data(), (int)x.size(), 16, 1, Requantizer::Shaping::FirstOrder);
    int worst = 0;
    for (size_t i = 100; i < x.size(); i++) worst = std::max(worst, std::abs(y[i] >> 16));
    CHECK(worst <= 4, "after clipping, silence must stay within a few LSB (got %d)", worst);
}

int main() {
    std::printf("=== requantize_test ===\n");
    testOnGrid();
    testIdentity();
    testUnityAndBias();
    testSubLsbSine();
    testState();
    testEdges();
    std::printf("=== %s (%d checks, %d failed) ===\n", g_fail ? "FAIL" : "PASS", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
