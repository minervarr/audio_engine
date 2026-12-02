// Measure a Bluetooth A2DP stream instead of guessing about it.
//
//     bt_stream_probe <MAC|name> [--seconds N] [--cushion MS]
//                     [--stall MS@SEC] [--rt] [--verify] [--csv file] [--cold-test]
//
// Streams a continuous 1 kHz + 440 Hz test tone straight through BluetoothSink
// with NO decoder, NO DSP and NO UI in the way, and prints one telemetry row a
// second. That is the bisect: if this tool drops out, the fault is the sink,
// the kernel socket or the radio; if it does not but the app does, the app's
// own decode/EQ thread is starving the sink.
//
// Columns (worst value in that second):
//   gap_ms    caller did not call write() for this long   -> app side
//   sleep_ms  pacing sleep woke this late                 -> scheduler
//   send_ms   ::send() took this long                     -> kernel/controller
//   outq_B    bytes still queued in the socket after send -> RADIO not draining
//   min_ms    smallest cushion the speaker saw            -> 0 = it ran dry
//   under     cushion-empty events                        -> an audible gap
//
// --stall MS@SEC  every SEC seconds the caller stops for MS. Proves the
//                 instrument: stalls below the cushion must show NO underrun,
//                 stalls above it exactly one each.
// --rt            SCHED_FIFO for this thread: tests the scheduler hypothesis.
// --verify        decodes our own packets with libsbc and checks that RTP
//                 sequence/timestamps are gapless and the tone never drops
//                 out, so any gap you hear is downstream of send().
//
// Run it beside `scripts/linux/bt-capture.sh` to put HCI-level evidence on the
// same clock (see that script).
#include <sbc/sbc.h>

#include <pthread.h>
#include <sched.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "backends/bluetooth/bluetooth_sink.h"
#include "backends/bluetooth/bluez_a2dp.h"

using namespace ae;
using Clock = std::chrono::steady_clock;

static bool matches(const bluez::SinkDevice& d, const std::string& want) {
    if (strcasecmp(d.address.c_str(), want.c_str()) == 0) return true;
    std::string n = d.name, w = want;
    for (char& c : n) c = (char)tolower((unsigned char)c);
    for (char& c : w) c = (char)tolower((unsigned char)c);
    return n.find(w) != std::string::npos;
}

// --- --verify: decode what we send and look for holes ----------------------
struct Verifier {
    sbc_t dec{};
    bool  init = false;
    bool  haveSeq = false;
    uint16_t nextSeq = 0;
    uint32_t nextTs = 0;
    uint64_t packets = 0, seqErrors = 0, tsErrors = 0, silentBlocks = 0, blocks = 0;
    int     rate = 44100;

    void packet(const uint8_t* p, size_t n) {
        if (n < 13) return;
        const uint16_t seq = (uint16_t)(p[2] << 8 | p[3]);
        const uint32_t ts  = (uint32_t)p[4] << 24 | p[5] << 16 | p[6] << 8 | p[7];
        if (haveSeq) {
            if (seq != nextSeq) ++seqErrors;
            if (ts != nextTs)   ++tsErrors;
        }
        haveSeq = true;
        ++packets;
        if (!init) { sbc_init(&dec, 0); init = true; }
        const uint8_t* f = p + 13;
        size_t left = n - 13;
        const int frames = p[12] & 0x0F;
        uint32_t samples = 0;
        for (int i = 0; i < frames && left > 0; ++i) {
            int16_t out[4096];
            size_t written = 0;
            const ssize_t used = sbc_decode(&dec, f, left, out, sizeof(out), &written);
            if (used <= 0) break;
            const size_t ns = written / 4;           // stereo S16 frames
            samples += (uint32_t)ns;
            // RMS of this frame: a 1 kHz tone at -12 dBFS never sits near 0.
            double e = 0;
            for (size_t k = 0; k < ns * 2; ++k) e += (double)out[k] * out[k];
            const double rms = ns ? std::sqrt(e / (ns * 2)) : 0;
            ++blocks;
            if (rms < 300.0) ++silentBlocks;         // expected ~ 6000
            f += used; left -= (size_t)used;
        }
        nextSeq = (uint16_t)(seq + 1);
        nextTs  = ts + samples;
    }
};

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <MAC|name> [--seconds N] [--cushion MS] "
                        "[--stall MS@SEC] [--rt] [--verify] [--csv file]\n", argv[0]);
        return 2;
    }
    const std::string want = argv[1];
    int seconds = 60, cushion = 0, stallMs = 0, stallEvery = 0;
    bool rt = false, verify = false, coldTest = false;
    int restarts = 0;
    const char* csvPath = nullptr;
    for (int i = 2; i < argc; ++i) {
        if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cushion") && i + 1 < argc) cushion = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--stall") && i + 1 < argc)
            sscanf(argv[++i], "%d@%d", &stallMs, &stallEvery);
        else if (!strcmp(argv[i], "--rt")) rt = true;
        else if (!strcmp(argv[i], "--restart") && i + 1 < argc) restarts = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--verify")) verify = true;
        else if (!strcmp(argv[i], "--cold-test")) coldTest = true;
        else if (!strcmp(argv[i], "--csv") && i + 1 < argc) csvPath = argv[++i];
        else { fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
    }

    if (rt) {
        sched_param sp{};
        sp.sched_priority = 10;
        const int r = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
        printf("# SCHED_FIFO: %s\n", r == 0 ? "granted" : "REFUSED (needs rtkit/limits)");
    }

    bluez::Bus bus;
    if (!bus.open()) { fprintf(stderr, "BlueZ unreachable: %s\n", bus.lastError().c_str()); return 1; }
    bluez::SinkDevice dev;
    bool found = false;
    for (const auto& d : bus.sinks()) if (matches(d, want)) { dev = d; found = true; break; }
    if (!found || !dev.connected) {
        fprintf(stderr, "no connected A2DP device matching \"%s\"\n", want.c_str());
        return 1;
    }

    BluetoothSink sink;
    if (cushion > 0) sink.setCushionMs(cushion);
    Verifier ver;
    if (verify) sink.packetTap = [&](const uint8_t* p, size_t n) { ver.packet(p, n); };

    if (!sink.open(dev)) { fprintf(stderr, "open: %s\n", sink.lastError().c_str()); return 1; }
    AudioFormat fmt{};
    fmt.sampleRate = 44100; fmt.channels = 2; fmt.bitDepth = 16; fmt.subslotBytes = 2;

    // How long does THIS speaker take to start rendering after a fresh stream?
    // Each round releases the transport, waits for the speaker to go idle,
    // starts cold with a given silent pre-roll and plays 8 beeps. The smallest
    // pre-roll at which you hear all 8 is the wake-up time; use it (plus a
    // margin) as BluetoothSink::kColdPrerollMs.
    if (coldTest) {
        const int prerolls[] = {0, 250, 500, 1000, 1500};
        for (int pr : prerolls) {
            sink.stop();
            sink.releaseTransport();
            printf("\n== pre-roll %d ms: waiting 7 s for the speaker to go idle...\n", pr);
            fflush(stdout);
            std::this_thread::sleep_for(std::chrono::seconds(7));
            sink.setColdPrerollMs(pr);
            if (!sink.configure(fmt) || !sink.start()) {
                fprintf(stderr, "cold start: %s\n", sink.lastError().c_str());
                return 1;
            }
            printf("   listen: 8 beeps\n");
            fflush(stdout);
            std::vector<int16_t> beep(2 * 44100 * 4 / 10, 0);   // 400 ms period
            for (size_t i = 0; i < 2 * 44100 * 15 / 100; i += 2)
                beep[i] = beep[i + 1] = (int16_t)(6000 * std::sin(2 * M_PI * 1000.0 / 44100 * (i / 2)));
            for (int b = 0; b < 8; ++b) {
                const uint8_t* p = (const uint8_t*)beep.data();
                int left = (int)(beep.size() * 2);
                while (left > 0) {
                    const int w = sink.write(p, left);
                    if (w < 0) { fprintf(stderr, "write: %s\n", sink.lastError().c_str()); return 1; }
                    p += w; left -= w;
                }
            }
            while (sink.pendingPlaybackMs() > 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            int heard = -1;
            printf("   how many beeps did you hear (0-8)? ");
            fflush(stdout);
            if (scanf("%d", &heard) != 1) break;
            printf("   pre-roll %d ms -> %d/8 heard\n", pr, heard);
        }
        sink.stop();
        sink.close();
        return 0;
    }
    if (!sink.configure(fmt)) { fprintf(stderr, "configure: %s\n", sink.lastError().c_str()); return 1; }
    if (!sink.start())        { fprintf(stderr, "start: %s\n", sink.lastError().c_str()); return 1; }

    // Manual track changes: each cycle must deliver its FIRST samples. The
    // tone is fed with start() already done (as BtOutput::configure now does),
    // and the verifier's first decoded frame is checked for sound.
    for (int r = 0; r < restarts; ++r) {
        const auto c0 = Clock::now();
        sink.stop();
        if (!sink.configure(fmt) || !sink.start()) {
            fprintf(stderr, "restart %d: %s\n", r, sink.lastError().c_str());
            return 1;
        }
        printf("# restart %d: stop+configure+start took %.1f ms\n", r,
               std::chrono::duration<double, std::milli>(Clock::now() - c0).count());
        const uint64_t before = ver.blocks, silentBefore = ver.silentBlocks;
        std::vector<int16_t> head(2 * 4096);
        for (size_t i = 0; i < head.size(); i += 2)
            head[i] = head[i + 1] = (int16_t)(6000 * std::sin(2 * M_PI * 1000.0 / 44100 * (i / 2)));
        sink.write((const uint8_t*)head.data(), (int)(head.size() * 2));
        printf("# restart %d: head frames %llu, silent %llu\n", r,
               (unsigned long long)(ver.blocks - before),
               (unsigned long long)(ver.silentBlocks - silentBefore));
    }

    printf("# device %s [%s]  cushion %d ms  %d s  stall %d ms every %d s\n",
           dev.name.c_str(), dev.address.c_str(), sink.cushionMs(), seconds,
           stallMs, stallEvery);
    FILE* csv = csvPath ? fopen(csvPath, "w") : nullptr;
    const char* hdr = "t_s,packets,under,gap_ms,sleep_ms,send_ms,outq_B,min_ms,max_ms\n";
    printf("%s", hdr);
    if (csv) fputs(hdr, csv);

    const double w1 = 2 * M_PI * 1000.0 / 44100, w2 = 2 * M_PI * 440.0 / 44100;
    uint64_t n = 0;
    std::vector<int16_t> buf(2 * 2048);
    const auto t0 = Clock::now();
    auto nextRow = t0 + std::chrono::seconds(1);
    auto nextStall = t0 + std::chrono::seconds(stallEvery > 0 ? stallEvery : 1 << 30);
    int rows = 0, qMin = 1 << 30, qMax = 0;

    while (std::chrono::duration<double>(Clock::now() - t0).count() < seconds) {
        for (size_t i = 0; i < buf.size(); i += 2, ++n) {
            const int16_t v = (int16_t)(4000 * std::sin(w1 * n) + 2000 * std::sin(w2 * n));
            buf[i] = buf[i + 1] = v;
        }
        const uint8_t* p = (const uint8_t*)buf.data();
        int left = (int)(buf.size() * 2);
        while (left > 0) {
            const int w = sink.write(p, left);
            if (w < 0) { fprintf(stderr, "write: %s\n", sink.lastError().c_str()); return 1; }
            p += w; left -= w;
        }
        const auto now = Clock::now();
        if (stallMs > 0 && now >= nextStall) {
            printf("# injecting %d ms caller stall\n", stallMs);
            std::this_thread::sleep_for(std::chrono::milliseconds(stallMs));
            nextStall += std::chrono::seconds(stallEvery);
        }
        if (now >= nextRow) {
            const auto s = sink.takeWindowStats();
            if (rows >= 2) { qMin = std::min(qMin, s.outqBytes); qMax = std::max(qMax, s.outqBytes); }
            char line[256];
            snprintf(line, sizeof line, "%d,%llu,%llu,%lld,%lld,%lld,%d,%d,%d\n", ++rows,
                     (unsigned long long)s.packets, (unsigned long long)s.underruns,
                     (long long)(s.writerGapUs / 1000), (long long)(s.oversleepUs / 1000),
                     (long long)(s.sendUs / 1000), s.outqBytes,
                     s.minAheadMs == (1 << 30) ? 0 : s.minAheadMs, s.maxAheadMs);
            fputs(line, stdout);
            if (csv) fputs(line, csv);
            fflush(stdout);
            nextRow += std::chrono::seconds(1);
        }
    }

    const auto t = sink.totalStats();
    sink.stop();
    sink.close();
    if (csv) fclose(csv);

    printf("\n== verdict ==\n");
    printf("underruns            : %llu (worst %lld ms)\n",
           (unsigned long long)t.underruns, (long long)(t.lateUs / 1000));
    printf("caller gap max       : %lld ms   %s\n", (long long)(t.writerGapUs / 1000),
           t.writerGapUs > (int64_t)sink.cushionMs() * 1000 ? "<-- starved by the caller" : "ok");
    printf("pacing sleep late max: %lld ms\n", (long long)(t.oversleepUs / 1000));
    printf("send() max           : %lld ms\n", (long long)(t.sendUs / 1000));
    // SIOCOUTQ counts socket memory, not payload, and sits on a plateau, so the
    // absolute value means nothing: what matters is whether it MOVED.
    printf("socket queue         : %d..%d B   %s\n", qMin == (1 << 30) ? 0 : qMin, qMax,
           qMax - (qMin == (1 << 30) ? 0 : qMin) > 16384 ? "<-- the link stopped draining" : "steady");
    if (verify)
        printf("verify: %llu packets, seq errors %llu, timestamp errors %llu, "
               "silent frames %llu of %llu\n", (unsigned long long)ver.packets,
               (unsigned long long)ver.seqErrors, (unsigned long long)ver.tsErrors,
               (unsigned long long)ver.silentBlocks, (unsigned long long)ver.blocks);
    if (t.underruns == 0 && qMax - (qMin == (1 << 30) ? 0 : qMin) <= 16384)
        printf("-> nothing the sender could see went wrong: if you HEARD a gap, it "
               "happened after the controller (radio/speaker). Check the btmon trace.\n");
    else if (t.underruns && t.writerGapUs > (int64_t)sink.cushionMs() * 1000)
        printf("-> the caller starved the stream (decode/DSP side).\n");
    else if (t.underruns)
        printf("-> gaps with a healthy caller: sink/kernel/radio.\n");
    return 0;
}
