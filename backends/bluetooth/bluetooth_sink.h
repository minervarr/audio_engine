#ifndef AE_BACKENDS_BLUETOOTH_BLUETOOTH_SINK_H
#define AE_BACKENDS_BLUETOOTH_BLUETOOTH_SINK_H

// A2DP playback: an ae::AudioSink whose device is a pair of headphones.
//
// The three files under it each do one thing -- a2dp_sbc.h negotiates,
// sbc_encoder.h encodes, bluez_endpoint.h owns the socket -- and this is where
// they meet: PCM in at one end, RTP/SBC packets out of an L2CAP socket at the
// other, with nothing in between that this project did not write.
//
// --- pacing, and why there is no writer thread ------------------------------
//
// An A2DP socket has no clock. Write faster than real time and the packets
// queue in the kernel until the link stalls; write slower and the headphones
// run dry. So the schedule is ours to keep, and write() keeps it by sleeping:
// it stays kBufferAheadMs ahead of where the music has got to and no further.
//
// That puts the sleeping on the DECODE thread, exactly as AlsaSink's blocking
// snd_pcm_writei does, and for the same reason -- a writer thread would need a
// ring in front of it, and a ring is a second place for the same audio to sit
// and a second thing to get wrong on flush(). The cost is the same as ALSA's:
// a decode stall longer than the cushion is audible. That is a real trade and
// it is the one this engine already makes everywhere else.
//
// --- what this backend is NOT ------------------------------------------------
//
// Not bit-perfect, and it says so: SBC is lossy, and the samples are quantised
// to 16 bits before the encoder sees them. activeFormat() reports 16, which is
// what makes the signal-chain readout name the encode instead of claiming a
// lossless chain over a radio link.
#include <atomic>
#include <condition_variable>
#include <functional>
#include <cstdint>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

#include "core/audio_sink.h"

#include "a2dp_sbc.h"
#include "bluez_a2dp.h"
#include "bluez_endpoint.h"
#include "sbc_encoder.h"

namespace ae {

class BluetoothSink : public ae::AudioSink {
public:
    BluetoothSink();
    ~BluetoothSink() override;

    BluetoothSink(const BluetoothSink&) = delete;
    BluetoothSink& operator=(const BluetoothSink&) = delete;

    // Register our endpoint on the device's adapter. Does NOT take the stream:
    // that happens in configure()/start(), because until a track is chosen
    // there is no rate to negotiate for.
    bool open(const bluez::SinkDevice& device);
    void close();

    // ae::AudioSink. Interleaved S16 native-endian PCM, which is what SBC
    // takes and therefore what activeFormat() reports regardless of the source.
    bool configure(const ae::AudioFormat& fmt) override;
    bool start() override;
    int  write(const uint8_t* data, int len) override;
    // stop() HALTS the stream but keeps the A2DP transport acquired, so the next
    // configure()/start() at the same format costs no D-Bus round trip and no
    // AVDTP START. Skipping tracks restarts the output every time, and Release +
    // Acquire per press made the radio the bottleneck (and, pressed quickly
    // enough, refused the Acquire outright). The transport is really given back
    // by close(), by a format change, or by the idle linger below.
    void stop() override;
    void flush() override;
    // Give the transport back now. close() does this; exposed for tools.
    void releaseTransport();
    int  pendingPlaybackMs() const override;
    ae::AudioFormat activeFormat() const override { return fmt_; }

    // The rates this device's SBC endpoint accepts, so the caller can pick one
    // instead of guessing -- the same role AlsaOutput::probeRates() serves.
    std::vector<int> supportedRates() const;

    // The negotiated configuration, for the signal-chain readout: which codec,
    // at what bitpool, in what channel mode. Empty before start().
    const a2dp::SbcCaps& configuration() const { return cfg_; }
    int  bitpool() const { return cfg_.maxBitpool; }
    bool streaming() const { return streaming_.load(); }

    // The cushion, runtime-settable BEFORE start() so a measurement tool can
    // sweep it (bt_stream_probe --cushion). The app never calls this.
    void setCushionMs(int ms) { cushionMs_ = ms < 20 ? 20 : ms; }
    int  cushionMs() const { return cushionMs_; }
    // Cold-start silence, ms; 0 disables. Set before start().
    void setColdPrerollMs(int ms) { prerollMs_ = ms < 0 ? 0 : ms; }

    // --- telemetry: how a gap is PROVED rather than guessed at -------------
    // Every number is taken on the caller's thread as part of the work it was
    // already doing (a clock read and an ioctl per packet, no allocation, no
    // lock). Each field is the WORST value seen, because a dropout is a worst
    // case: an average hides exactly the event being hunted.
    //
    //   writerGapUs  time between write() returning and being called again.
    //                Larger than the cushion = the CALLER starved us (decode,
    //                EQ, resampling, the UI) -- the app, not the radio.
    //   oversleepUs  how late the pacing sleep woke: the scheduler's fault.
    //   sendUs       how long ::send() + the EAGAIN wait took: the kernel/
    //                controller not accepting data.
    //   outqBytes    bytes still unsent in the socket (SIOCOUTQ) right after a
    //                send. It grows only when the RADIO is not draining, which
    //                is what tells a link problem from an app problem.
    //   aheadMs      the cushion as the speaker would see it, min and max.
    struct StreamStats {
        uint64_t packets = 0, underruns = 0, sendWaits = 0;
        int64_t  writerGapUs = 0, oversleepUs = 0, sendUs = 0, lateUs = 0;
        int      outqBytes = 0;
        int      minAheadMs = 1 << 30, maxAheadMs = 0;
        uint16_t lastSeq = 0;
    };
    const StreamStats& totalStats() const { return total_; }
    // The same fields since the previous call, then reset: one row per second
    // in the probe's CSV.
    StreamStats takeWindowStats() { StreamStats w = win_; win_ = StreamStats{}; return w; }
    // Every finished packet (RTP header included) as it is handed to the
    // socket. For bt_stream_probe --verify; empty in the app.
    std::function<void(const uint8_t*, size_t)> packetTap;

    // Why the last open()/configure()/start() failed, in BlueZ's own words
    // where there are any. "Another application is streaming to this device"
    // is the one that matters and the one this backend exists to say out loud.
    const std::string& lastError() const { return lastError_; }

private:
    bool negotiate(int rate, int channels);
    // Both of these run with mu_ held (sendPacket may release it while pacing).
    bool sendPacket(std::unique_lock<std::mutex>& lk, uint64_t epoch);
    int  writeLocked(std::unique_lock<std::mutex>& lk, const uint8_t* data, int len,
                     uint64_t epoch);
    void haltLocked();
    void releaseHeldLocked();
    void lingerLoop();
    void resetClock();
    void rebaseClock();
    int64_t nowUs() const;

    // What we tell BlueZ we can PRODUCE. Every field the format has, because
    // refusing a device's preference to save a branch here would be refusing
    // music. The bitpool ceiling is the A2DP specification's own "high
    // quality" figure for 44.1 kHz joint stereo; the sink's own maximum is
    // what actually binds, and selectSbcConfiguration() applies it.
    static a2dp::SbcCaps ourCapabilities();

    // How far ahead of real time write() runs. 120 ms was tried first and was
    // too thin: any stall of the decode thread or the radio longer than that
    // emptied the speaker's buffer and was heard as a brief stop every ~30 s.
    // 400 ms rides those out; the price is that a Stop or a seek has that much
    // stale audio to drain, which pendingPlaybackMs() reports so the player
    // drains it rather than cutting it. Cushion-empty events are logged
    // ("underrun") so a gap that survives this can be blamed on the radio.
    static constexpr int kDefaultBufferAheadMs = 400;

    // The RTP-SBC payload header carries the frame count in FOUR bits, so a
    // packet can never hold more than 15 frames however large the MTU is.
    static constexpr int kMaxFramesPerPacket = 15;

    bluez::SinkDevice   device_{};
    bluez::Endpoint     endpoint_;
    bluez::Transport    transport_{};
    a2dp::SbcEncoder    encoder_;
    a2dp::SbcCaps       cfg_{};
    ae::AudioFormat     fmt_{};
    std::string         lastError_;

    bool  opened_    = false;
    bool  configured_ = false;
    std::atomic<bool> streaming_{false};

    // ONE lock for the whole stream state (packet, carry, clock, fd). The
    // decode thread is inside write() -- encoding, send(), pacing -- while the
    // UI thread calls stop()/flush() (track change, seek). Unlocked, that was
    // a send() on a closed (possibly reused) descriptor and a torn packet.
    // The pacing sleep waits on cv_ with mu_ RELEASED, so stop()/flush() are
    // never made to wait out a cushion's worth of sleep.
    mutable std::mutex      mu_;
    std::condition_variable cv_;
    // Bumped by flush()/stop(): a writer that wakes to a different epoch than
    // it started with was cut off, and returns instead of sending stale audio.
    uint64_t epoch_ = 0;

    // Transport kept acquired while halted (see stop()), until the linger
    // expires or something needs it released.
    bool held_ = false;
    std::thread             lingerThread_;
    std::condition_variable lingerCv_;
    bool                    lingerStop_ = false;
    int64_t                 haltedAtUs_ = 0;
    static constexpr int kLingerMs = 5000;

    // Cold-start pre-roll (see write()). Silence led in after a FRESH Acquire
    // so the speaker's wake-up eats it instead of the first notes. Measured,
    // not guessed: bt_stream_probe --cold-test. MATRIX_BT_PREROLL_MS overrides.
    static constexpr int kColdPrerollMs = 1000;
    int     prerollMs_       = kColdPrerollMs;
    bool    prerollPending_  = false;
    bool    firstWrite_      = false;
    int64_t prerollUs_       = 0;    // silence queued at the front of the stream
    int64_t acquiredAtUs_    = 0;
    int     lastOutq_        = 0;   // last sampled SIOCOUTQ
    static constexpr int kSendPatienceMs = 2000;

    // The packet under construction: an RTP header, the one-byte SBC payload
    // header, then whole frames.
    std::vector<uint8_t> packet_;
    size_t   packetFill_    = 0;
    int      packetFrames_  = 0;
    int      framesPerPacket_ = 1;

    // Partial PCM left over from a write() that did not end on a frame
    // boundary. One frame's worth at most, and it is why write() can accept any
    // length rather than demanding multiples of codeSize().
    std::vector<uint8_t> pcmCarry_;
    size_t   carryFill_ = 0;

    uint16_t seq_       = 0;
    uint32_t rtpTime_   = 0;
    uint32_t ssrc_      = 0;
    int64_t  clockStartUs_ = 0;
    int64_t  framesSent_   = 0;
    int      underruns_    = 0;   // cushion-empty events this stream
    int      cushionMs_    = kDefaultBufferAheadMs;
    int64_t  lastWriteEndUs_ = 0;
    int      droppedBeforeStart_ = 0;
    int      eventLogs_    = 0;   // capped, so a bad link cannot flood the log
    StreamStats total_{}, win_{};
    void noteLate(const char* what, int64_t us);
};

}  // namespace ae

#endif  // AE_BACKENDS_BLUETOOTH_BLUETOOTH_SINK_H
