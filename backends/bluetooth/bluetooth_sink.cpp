#include "bluetooth_sink.h"

#include <errno.h>
#include <poll.h>
#include <linux/sockios.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <cstring>
#include <thread>

namespace ae {
namespace {

// The device's transport goes through this many states before it carries
// audio, and BlueZ drives them asynchronously. Long enough for a headset to
// wake its radio, short enough that a device that is not coming back does not
// hold the UI.
constexpr int kNegotiateTimeoutMs = 6000;

void btLog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void btLog(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::printf("[Bluetooth] ");
    std::vprintf(fmt, ap);
    std::printf("\n");
    va_end(ap);
    std::fflush(stdout);
}

}  // namespace

BluetoothSink::BluetoothSink() {
    // A random-enough SSRC. RTP wants it unique per source; nothing on an A2DP
    // link multiplexes sources, so any stable value does -- this one just
    // avoids two players on one machine picking the same number.
    ssrc_ = (uint32_t)(uintptr_t)this ^ (uint32_t)::getpid();
}

BluetoothSink::~BluetoothSink() { close(); }

a2dp::SbcCaps BluetoothSink::ourCapabilities() {
    a2dp::SbcCaps c;
    c.freq        = a2dp::kFreq16000 | a2dp::kFreq32000 |
                    a2dp::kFreq44100 | a2dp::kFreq48000;
    c.channelMode = a2dp::kChanMono | a2dp::kChanDual |
                    a2dp::kChanStereo | a2dp::kChanJointStereo;
    c.blockLength = a2dp::kBlocks4 | a2dp::kBlocks8 |
                    a2dp::kBlocks12 | a2dp::kBlocks16;
    c.subbands    = a2dp::kSubbands4 | a2dp::kSubbands8;
    c.allocation  = a2dp::kAllocSnr | a2dp::kAllocLoudness;
    c.minBitpool  = 2;
    c.maxBitpool  = 53;
    return c;
}

int64_t BluetoothSink::nowUs() const {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000ll + ts.tv_nsec / 1000;
}

bool BluetoothSink::open(const bluez::SinkDevice& device) {
    close();
    lastError_.clear();

    if (device.path.empty() || device.adapter.empty()) {
        lastError_ = "no such Bluetooth device";
        return false;
    }
    if (!device.hasSbc && !device.offersSink) {
        lastError_ = device.name + " has published no SBC endpoint";
        return false;
    }

    device_ = device;
    if (!endpoint_.start(device.adapter, ourCapabilities())) {
        lastError_ = endpoint_.lastError();
        if (lastError_.empty()) lastError_ = "could not register an A2DP endpoint";
        return false;
    }

    // Connected, a sink, but BlueZ has not discovered its endpoints because no
    // one connected A2DP (PipeWire normally does). Our endpoint is registered
    // now, so connect the profile ourselves and wait for the SBC endpoint.
    if (!device_.hasSbc) {
        if (!endpoint_.connectProfile(device.path)) {
            lastError_ = endpoint_.lastError();
            if (lastError_.empty())
                lastError_ = "could not connect A2DP on " + device.name;
            endpoint_.stop();
            return false;
        }
        bool found = false;
        bluez::Bus bus;
        if (bus.open()) {
            for (int waited = 0; waited < kNegotiateTimeoutMs && !found; waited += 200) {
                for (const bluez::SinkDevice& d : bus.sinks())
                    if (d.path == device.path && d.hasSbc) { device_ = d; found = true; break; }
                if (!found) std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
        }
        if (!found) {
            lastError_ = device.name + " connected but published no SBC endpoint";
            endpoint_.stop();
            return false;
        }
    }
    opened_ = true;
    btLog("endpoint registered on %s for %s [%s]", device.adapter.c_str(),
         device.name.c_str(), device.address.c_str());
    return true;
}

void BluetoothSink::close() {
    // The linger thread first: it takes mu_ and calls into endpoint_, both of
    // which are about to go away.
    {
        std::lock_guard<std::mutex> lk(mu_);
        lingerStop_ = true;
    }
    lingerCv_.notify_all();
    if (lingerThread_.joinable()) lingerThread_.join();
    lingerStop_ = false;

    releaseTransport();
    endpoint_.stop();
    opened_ = false;
    configured_ = false;
    cfg_ = a2dp::SbcCaps{};
    fmt_ = ae::AudioFormat{};
}

std::vector<int> BluetoothSink::supportedRates() const {
    std::vector<int> out;
    const uint8_t f = device_.sbcCaps.freq;
    if (f & a2dp::kFreq16000) out.push_back(16000);
    if (f & a2dp::kFreq32000) out.push_back(32000);
    if (f & a2dp::kFreq44100) out.push_back(44100);
    if (f & a2dp::kFreq48000) out.push_back(48000);
    return out;
}

// Make BlueZ configure US, at this rate.
//
// The profile is taken DOWN and brought back up, because SelectConfiguration is
// only asked during profile connect -- there is no D-Bus verb for "renegotiate".
// A device already connected through somebody else's endpoint (PipeWire's, on
// an ordinary desktop) will simply configure that one again, which is the
// failure this reports rather than hides.
bool BluetoothSink::negotiate(int rate, int channels) {
    endpoint_.setPreferredFormat(rate, channels);

    // Already ours, and already right: nothing to do. Re-negotiating here would
    // drop the stream at every track boundary in an album at one rate.
    if (endpoint_.hasTransport() &&
        endpoint_.transportDevice() == device_.path) {
        const a2dp::SbcCaps cur = endpoint_.configuration();
        if (a2dp::sbcFrequencyHz(cur.freq) == rate &&
            a2dp::sbcChannels(cur.channelMode) == channels) {
            cfg_ = cur;
            return true;
        }
    }

    endpoint_.disconnectProfile(device_.path);
    if (!endpoint_.connectProfile(device_.path)) {
        lastError_ = endpoint_.lastError();
        if (lastError_.empty())
            lastError_ = "could not bring up A2DP on " + device_.name;
        return false;
    }
    if (!endpoint_.waitForTransport(device_.path, kNegotiateTimeoutMs)) {
        // The single most likely reason, named, because "it did not work" is
        // what this whole backend exists to stop saying.
        lastError_ = "BlueZ gave the stream to another application (PipeWire, "
                     "most likely). Release " + device_.name + " there first.";
        return false;
    }
    cfg_ = endpoint_.configuration();
    return true;
}

bool BluetoothSink::configure(const ae::AudioFormat& want) {
    lastError_.clear();
    if (!opened_) {
        lastError_ = "no Bluetooth device is open";
        return false;
    }

    const int channels = want.channels > 0 ? want.channels : 2;
    const std::vector<int> rates = supportedRates();
    if (std::find(rates.begin(), rates.end(), want.sampleRate) == rates.end()) {
        std::string list;
        for (size_t i = 0; i < rates.size(); ++i)
            list += (i ? ", " : "") + std::to_string(rates[i]);
        lastError_ = device_.name + " accepts " + list + " Hz, not " +
                     std::to_string(want.sampleRate);
        return false;
    }

    std::unique_lock<std::mutex> lk(mu_);
    if (streaming_) haltLocked();

    // A track change at the format we are already running: nothing to
    // negotiate, nothing to re-acquire. Only the encoder is reset, so one
    // track's filter state cannot leak into the next.
    const bool same = held_ && configured_ &&
                      fmt_.sampleRate == want.sampleRate && fmt_.channels == channels &&
                      endpoint_.hasTransport() &&
                      endpoint_.transportDevice() == device_.path;
    if (same) {
        if (!encoder_.init(cfg_)) {
            lastError_ = "libsbc refused the configuration BlueZ negotiated";
            return false;
        }
        return true;
    }
    // A different format (renegotiation drops the transport underneath us), or
    // the transport is already gone: give ours back before BlueZ takes it.
    releaseHeldLocked();
    configured_ = false;
    if (!negotiate(want.sampleRate, channels)) return false;

    if (!cfg_.isConfiguration()) {
        lastError_ = "BlueZ configured this endpoint with something that is not "
                     "a single SBC configuration";
        return false;
    }

    fmt_ = ae::AudioFormat{};
    fmt_.sampleRate   = a2dp::sbcFrequencyHz(cfg_.freq);
    fmt_.channels     = a2dp::sbcChannels(cfg_.channelMode);
    // SBC's input is S16 and nothing above can change that. Stated rather than
    // carried through from the request, so the readout names the truncation.
    fmt_.bitDepth     = 16;
    fmt_.subslotBytes = 2;
    fmt_.isFloat      = false;

    if (!encoder_.init(cfg_)) {
        lastError_ = "libsbc refused the configuration BlueZ negotiated";
        return false;
    }

    configured_ = true;
    btLog("negotiated SBC %d Hz, %d ch, bitpool %u, %zu-byte frames",
         fmt_.sampleRate, fmt_.channels, cfg_.maxBitpool, encoder_.frameLength());
    return true;
}

bool BluetoothSink::start() {
    if (!configured_) {
        lastError_ = "configure() has not run";
        return false;
    }
    std::unique_lock<std::mutex> lk(mu_);
    if (streaming_) return true;

    // Still holding the socket from the last halt: reuse it unless the link
    // has died in the meantime (hangup/error on the fd, or BlueZ cleared it).
    if (held_) {
        struct pollfd p{};
        p.fd = transport_.fd;
        p.events = 0;
        const bool dead = transport_.fd < 0 || !endpoint_.hasTransport() ||
                          (poll(&p, 1, 0) > 0 &&
                           (p.revents & (POLLERR | POLLHUP | POLLNVAL)));
        if (dead) {
            btLog("held transport is gone; re-acquiring");
            releaseHeldLocked();
        }
    }
    bool freshTransport = false;
    if (!held_) {
        freshTransport = true;
        const int64_t t0 = nowUs();
        if (!endpoint_.acquire(transport_)) {
            lastError_ = endpoint_.lastError();
            if (lastError_.empty()) lastError_ = "could not acquire the A2DP socket";
            return false;
        }
        held_ = true;
        acquiredAtUs_ = nowUs();
        btLog("Acquire took %lld ms", (long long)((acquiredAtUs_ - t0) / 1000));
    }
    // A FRESH stream is cold: BlueZ has run AVDTP START but the speaker still
    // has to wake its renderer, and A2DP gives the sender no "ready" signal, so
    // the first packets are lost. Armed here, paid by the first write() (decode
    // thread). A held transport is already rendering and never arms it.
    if (const char* e = std::getenv("MATRIX_BT_PREROLL_MS"))
        prerollMs_ = std::max(0, std::min(5000, std::atoi(e)));
    prerollPending_ = freshTransport && prerollMs_ > 0;
    prerollUs_ = 0;
    firstWrite_ = true;

    // How many whole frames fit under the link's MTU, never more than the
    // payload header's four-bit frame count can express.
    const size_t overhead = a2dp::kRtpHeaderBytes + a2dp::kSbcPayloadHeaderBytes;
    size_t mtu = transport_.writeMtu;
    if (mtu <= overhead + encoder_.frameLength()) {
        // A link that cannot carry one frame plus its headers is not a link we
        // can use; better said now than as a stream of EMSGSIZE.
        if (mtu == 0) mtu = overhead + encoder_.frameLength();  // BlueZ said nothing
    }
    framesPerPacket_ = (int)((mtu - overhead) / encoder_.frameLength());
    framesPerPacket_ = std::max(1, std::min(framesPerPacket_, kMaxFramesPerPacket));

    packet_.assign(overhead + (size_t)framesPerPacket_ * encoder_.frameLength(), 0);
    packetFill_   = overhead;
    packetFrames_ = 0;

    pcmCarry_.assign(encoder_.codeSize(), 0);
    carryFill_ = 0;

    // The RTP stream continues across a halt on the same transport: restarting
    // the sequence and timestamp mid-stream is a discontinuity the speaker has
    // to resynchronise on (and bt_stream_probe --verify counts as an error).
    if (freshTransport) { seq_ = 0; rtpTime_ = 0; }
    underruns_ = 0;
    droppedBeforeStart_ = 0;
    eventLogs_ = 0;
    total_ = StreamStats{};
    win_   = StreamStats{};
    if (freshTransport) resetClock(); else rebaseClock();
    streaming_ = true;
    lingerCv_.notify_all();

    btLog("streaming to %s: MTU %u, %d frames/packet, %d ms ahead",
         device_.name.c_str(), (unsigned)transport_.writeMtu, framesPerPacket_,
         cushionMs_);
    return true;
}

// One worst-case field raised in both the running total and the window, and a
// capped log line when it is big enough to be heard.
void BluetoothSink::noteLate(const char* what, int64_t us) {
    if (eventLogs_ < 60) {
        ++eventLogs_;
        btLog("%s %lld ms (stream %.1f s)", what, (long long)(us / 1000),
              fmt_.sampleRate > 0 ? (double)framesSent_ / fmt_.sampleRate : 0.0);
    }
}

void BluetoothSink::resetClock() {
    lastWriteEndUs_ = 0;
    clockStartUs_ = nowUs();
    framesSent_   = 0;
}

// Re-anchor the pacing clock WITHOUT forgetting what is still in flight.
//
// Audio already handed to the socket cannot be recalled: the kernel queue and
// the speaker's buffer still hold it and will play it out. resetClock() on
// every flush/restart declared them empty, so each skip pushed a fresh cushion
// on top of the last one's backlog, the socket filled, send() stalled and the
// stream was declared dead -- skipping quickly killed playback. Carrying the
// backlog over keeps the pacing honest: the new track's first packets go out
// at once (the backlog is below the cushion), and a burst of skips throttles
// instead of piling up.
void BluetoothSink::rebaseClock() {
    int64_t aheadUs = 0;
    if (fmt_.sampleRate > 0 && framesSent_ > 0) {
        const int64_t playedUs = framesSent_ * 1000000ll / fmt_.sampleRate;
        aheadUs = playedUs - (nowUs() - clockStartUs_);
    }
    lastWriteEndUs_ = 0;
    clockStartUs_   = nowUs();
    framesSent_     = aheadUs > 0 ? aheadUs * fmt_.sampleRate / 1000000ll : 0;
}

// Hand the packet under construction to the radio, then wait until we are no
// longer further ahead than the cushion allows.
bool BluetoothSink::sendPacket(std::unique_lock<std::mutex>& lk, uint64_t epoch) {
    if (packetFrames_ <= 0) return true;

    // Underrun: real time has overtaken everything we have sent, so the
    // speaker has been playing its own buffer dry. Say so (the only way to tell
    // our thread from the radio), and re-anchor the clock to "empty" so the
    // cushion is rebuilt from honest numbers rather than a negative one.
    if (framesSent_ > 0 && fmt_.sampleRate > 0) {
        const int64_t playedUs = framesSent_ * 1000000ll / fmt_.sampleRate;
        const int64_t lateUs   = (nowUs() - clockStartUs_) - playedUs;
        if (lateUs > 10000) {
            ++underruns_;
            ++total_.underruns; ++win_.underruns;
            total_.lateUs = std::max(total_.lateUs, lateUs);
            win_.lateUs   = std::max(win_.lateUs, lateUs);
            btLog("underrun #%d: cushion empty for %lld ms", underruns_,
                  (long long)(lateUs / 1000));
            clockStartUs_ = nowUs() - playedUs;
        }
    }

    a2dp::writeRtpHeader(packet_.data(), seq_++, rtpTime_, ssrc_);
    // The RTP-SBC payload header: fragmentation flags (all zero -- a whole
    // number of frames per packet is the point of framesPerPacket_) and the
    // frame count in the low four bits.
    packet_[a2dp::kRtpHeaderBytes] = (uint8_t)(packetFrames_ & 0x0F);

    // Samples per SBC frame is EXACTLY blocks x subbands (128 for 16x8), which
    // is codeSize() / (2 bytes x channels). It used to be derived from
    // frameDurationUs() x rate, and that microsecond figure is truncated
    // (2902.49 -> 2902), so the product came out 127. Both the RTP timestamp
    // and the pacing clock then ran 0.78% slow: the sink sent audio 0.78%
    // faster than the speaker plays it, its buffer filled by ~8 ms every
    // second, and it overflowed with a brief stop about every 30 s.
    // Found by bt_stream_probe --verify (timestamp errors on every packet).
    const int samplesPerFrame =
        (int)(encoder_.codeSize() / (2u * (size_t)std::max(1, fmt_.channels)));
    const int64_t framesInPacket = (int64_t)samplesPerFrame * packetFrames_;
    rtpTime_ += (uint32_t)framesInPacket;

    if (packetTap) packetTap(packet_.data(), packetFill_);
    const int64_t sendT0 = nowUs();
    ssize_t wrote = ::send(transport_.fd, packet_.data(), packetFill_, MSG_NOSIGNAL);
    int waitedMs = 0;
    while (wrote < 0 && (errno == EAGAIN || errno == EINTR)) {
        // The kernel's socket buffer is full, which means the LINK is behind
        // rather than us. Waiting on the fd is the honest response; dropping
        // the packet would be a click.
        struct pollfd p{};
        p.fd = transport_.fd;
        p.events = POLLOUT;
        // 200 ms was the whole patience once, and a speaker that is merely
        // slow to drain (it has just been handed a skip's worth of audio) was
        // declared dead. Real failures arrive as EPIPE/ECONNRESET, not as a
        // full queue; give a congested link a couple of seconds.
        if (poll(&p, 1, 200) <= 0 && (waitedMs += 200) >= kSendPatienceMs) break;
        ++total_.sendWaits; ++win_.sendWaits;
        wrote = ::send(transport_.fd, packet_.data(), packetFill_, MSG_NOSIGNAL);
    }
    const int64_t sendUs = nowUs() - sendT0;
    // Telemetry only, so sampled: one ioctl per ~8 packets is plenty to see a
    // queue that is not draining, and saves a syscall on most sends.
    int outq = lastOutq_;
    if ((total_.packets & 7u) == 0) {
        if (ioctl(transport_.fd, SIOCOUTQ, &outq) != 0) outq = 0;
        lastOutq_ = outq;
    }
    ++total_.packets; ++win_.packets;
    total_.lastSeq = win_.lastSeq = (uint16_t)(seq_ - 1);
    total_.sendUs  = std::max(total_.sendUs, sendUs);
    win_.sendUs    = std::max(win_.sendUs, sendUs);
    total_.outqBytes = std::max(total_.outqBytes, outq);
    win_.outqBytes   = std::max(win_.outqBytes, outq);
    if (sendUs > 20000) noteLate("send() blocked", sendUs);

    packetFill_   = a2dp::kRtpHeaderBytes + a2dp::kSbcPayloadHeaderBytes;
    packetFrames_ = 0;

    if (wrote < 0) {
        // EPIPE / ECONNRESET: the headphones went. Not recoverable here, and
        // the caller learns it from write() returning -1.
        lastError_ = std::string("the A2DP link failed: ") + strerror(errno);
        btLog("%s", lastError_.c_str());
        streaming_ = false;
        ++epoch_;
        return false;
    }

    framesSent_ += framesInPacket;

    // The pacing. Sleep until real time has caught up to within the cushion of
    // where the music has got to. Note this can sleep for zero -- at the start
    // of a track the whole cushion is filled as fast as the socket takes it,
    // which is what makes playback begin without a gap.
    if (fmt_.sampleRate > 0) {
        const int64_t playedUs = framesSent_ * 1000000ll / fmt_.sampleRate;
        const int64_t dueUs    = playedUs - (int64_t)cushionMs_ * 1000ll;
        const int64_t elapsed  = nowUs() - clockStartUs_;
        const int64_t aheadMs = (playedUs - elapsed) / 1000;
        total_.minAheadMs = std::min<int64_t>(total_.minAheadMs, aheadMs);
        win_.minAheadMs   = std::min<int64_t>(win_.minAheadMs, aheadMs);
        total_.maxAheadMs = std::max<int64_t>(total_.maxAheadMs, aheadMs);
        win_.maxAheadMs   = std::max<int64_t>(win_.maxAheadMs, aheadMs);
        if (dueUs > elapsed) {
            const int64_t want = dueUs - elapsed;
            const int64_t t0 = nowUs();
            // Waits with mu_ RELEASED, and ends early the moment stop() or
            // flush() moves the epoch: a track change must not sit out a
            // cushion's worth of sleep for audio that is being thrown away.
            cv_.wait_for(lk, std::chrono::microseconds(want),
                         [&] { return epoch_ != epoch; });
            if (epoch_ == epoch) {
                const int64_t over = (nowUs() - t0) - want;
                total_.oversleepUs = std::max(total_.oversleepUs, over);
                win_.oversleepUs   = std::max(win_.oversleepUs, over);
                if (over > 20000) noteLate("pacing sleep woke late by", over);
            }
        }
    }
    return true;
}

int BluetoothSink::write(const uint8_t* data, int len) {
    if (!data || len <= 0) return streaming_ ? 0 : -1;
    std::unique_lock<std::mutex> lk(mu_);
    if (!streaming_) {
        // Refused, and said so ONCE: a write before start() is audio thrown
        // away, which is how a track once lost its first ten seconds.
        if (opened_ && droppedBeforeStart_++ == 0)
            btLog("write before start(): audio is being dropped");
        return -1;
    }
    const uint64_t epoch = epoch_;

    if (lastWriteEndUs_ != 0) {
        const int64_t gap = nowUs() - lastWriteEndUs_;
        total_.writerGapUs = std::max(total_.writerGapUs, gap);
        win_.writerGapUs   = std::max(win_.writerGapUs, gap);
        if (gap > (int64_t)cushionMs_ * 1000 / 2) noteLate("caller did not write for", gap);
    }

    // The clock starts with the first sample, not with start(): the decoder
    // takes a moment to produce it, and that wait is not an underrun. The
    // backlog from a previous halt is kept (rebaseClock).
    if (firstWrite_) {
        firstWrite_ = false;
        rebaseClock();
    }

    // Cold start: lead with silence, so the speaker's wake-up swallows that
    // instead of the opening of the track. Time already spent since Acquire
    // (decoder start-up) counts toward it.
    if (prerollPending_) {
        prerollPending_ = false;
        const int64_t needUs = (int64_t)prerollMs_ * 1000 - (nowUs() - acquiredAtUs_);
        if (needUs > 0 && fmt_.sampleRate > 0) {
            const size_t bytesPerSample = 2u * (size_t)std::max(1, fmt_.channels);
            size_t bytes = (size_t)(needUs * fmt_.sampleRate / 1000000ll) * bytesPerSample;
            bytes -= bytes % encoder_.codeSize();   // whole SBC frames only
            if (bytes > 0) {
                std::vector<uint8_t> silence(bytes, 0);
                prerollUs_ = (int64_t)(bytes / bytesPerSample) * 1000000ll / fmt_.sampleRate;
                btLog("cold start: Acquire -> first audio %lld ms, pre-roll %lld ms",
                      (long long)((nowUs() - acquiredAtUs_) / 1000),
                      (long long)(prerollUs_ / 1000));
                if (writeLocked(lk, silence.data(), (int)bytes, epoch) < 0) return -1;
                if (epoch_ != epoch) return len;
            }
        }
    }
    const int n = writeLocked(lk, data, len, epoch);
    if (n < 0) return -1;
    lastWriteEndUs_ = nowUs();
    return n;
}

// Encode and send `len` bytes of interleaved S16 PCM. mu_ held. Returns the
// bytes consumed, or -1 on a dead link. A flush/stop that lands while pacing
// ends it early; the caller sees that as epoch_ != epoch.
int BluetoothSink::writeLocked(std::unique_lock<std::mutex>& lk, const uint8_t* data,
                               int len, uint64_t epoch) {
    const size_t codeSize = encoder_.codeSize();
    const size_t frameLen = encoder_.frameLength();
    int consumed = 0;

    while (consumed < len) {
        // Fill one frame's worth of PCM, from the carry first.
        const size_t need = codeSize - carryFill_;
        const size_t have = (size_t)(len - consumed);
        const size_t take = std::min(need, have);
        std::memcpy(pcmCarry_.data() + carryFill_, data + consumed, take);
        carryFill_ += take;
        consumed   += (int)take;
        if (carryFill_ < codeSize) break;    // wait for the rest of the frame

        const size_t wrote =
            encoder_.encode(pcmCarry_.data(), packet_.data() + packetFill_,
                            packet_.size() - packetFill_);
        carryFill_ = 0;
        if (wrote != frameLen) {
            lastError_ = "the SBC encoder refused a frame";
            btLog("%s", lastError_.c_str());
            streaming_ = false;
            ++epoch_;
            return -1;
        }
        packetFill_ += wrote;
        ++packetFrames_;

        if (packetFrames_ >= framesPerPacket_) {
            if (!sendPacket(lk, epoch)) return -1;
            // Cut off while pacing: stop()/flush() already reset the packet
            // state, and what is left of THIS buffer belongs to the stream
            // that was thrown away.
            if (epoch_ != epoch) return len;
        }
    }
    return consumed;
}

// Everything not yet sent, dropped.
//
// What CAN be dropped is our own cushion -- the kernel's socket buffer and the
// radio's are not ours to clear, and there is no A2DP verb that empties them.
// the cushion is therefore the whole worst case for a Stop, which is why it
// is kept as small as underruns allow.
void BluetoothSink::flush() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!streaming_) return;
        carryFill_    = 0;
        packetFill_   = a2dp::kRtpHeaderBytes + a2dp::kSbcPayloadHeaderBytes;
        packetFrames_ = 0;
        // Re-anchor: the next write() must not believe it is still the cushion ahead of
        // a track that has been thrown away, or it would sleep through the start
        // of the new one.
        rebaseClock();
        prerollUs_ = 0;
        prerollPending_ = false;
        ++epoch_;
    }
    cv_.notify_all();   // a writer asleep in its pacing wait goes home now
}

int BluetoothSink::pendingPlaybackMs() const {
    std::lock_guard<std::mutex> lk(mu_);
    if (!streaming_ || fmt_.sampleRate <= 0) return 0;
    const int64_t playedUs = framesSent_ * 1000000ll / fmt_.sampleRate;
    const int64_t elapsed  = nowUs() - clockStartUs_;
    // The cold-start silence sits at the FRONT of what is queued, so the part
    // of the backlog that is music is what remains after it has played. The
    // player derives the position from (written - pending); counting silence
    // as pending music would read as negative time until it had passed.
    const int64_t silenceAheadUs = std::max<int64_t>(0, prerollUs_ - elapsed);
    const int64_t aheadUs  = playedUs - elapsed - silenceAheadUs;
    return aheadUs <= 0 ? 0 : (int)(aheadUs / 1000);
}

// Stop WRITING; keep the socket. mu_ held.
void BluetoothSink::haltLocked() {
    if (!streaming_) return;
    if (total_.packets > 0)
        btLog("stream summary: %llu packets, %llu underruns (worst %lld ms), "
              "caller gap max %lld ms, sleep late max %lld ms, send max %lld ms, "
              "socket queue max %d B, cushion %d..%d ms",
              (unsigned long long)total_.packets, (unsigned long long)total_.underruns,
              (long long)(total_.lateUs / 1000), (long long)(total_.writerGapUs / 1000),
              (long long)(total_.oversleepUs / 1000), (long long)(total_.sendUs / 1000),
              total_.outqBytes, total_.minAheadMs, total_.maxAheadMs);
    streaming_ = false;
    ++epoch_;
    prerollUs_ = 0;
    prerollPending_ = false;
    carryFill_    = 0;
    packetFill_   = a2dp::kRtpHeaderBytes + a2dp::kSbcPayloadHeaderBytes;
    packetFrames_ = 0;
    // framesSent_/clockStartUs_ are KEPT: start() rebases onto them so the
    // backlog still sitting in the socket is not forgotten.
    haltedAtUs_   = nowUs();
}

void BluetoothSink::stop() {
    {
        std::unique_lock<std::mutex> lk(mu_);
        if (!streaming_) return;
        haltLocked();
        // One short-lived watcher gives the socket back if nobody restarts
        // within kLingerMs. Without it a Stop would leave an AVDTP stream
        // "started" over silence indefinitely, and nothing else could have
        // the headphones.
        if (held_ && !lingerThread_.joinable())
            lingerThread_ = std::thread([this] { lingerLoop(); });
    }
    cv_.notify_all();
    lingerCv_.notify_all();
}

void BluetoothSink::lingerLoop() {
    std::unique_lock<std::mutex> lk(mu_);
    while (!lingerStop_) {
        if (!held_ || streaming_) {
            lingerCv_.wait(lk, [&] { return lingerStop_ || (held_ && !streaming_); });
            continue;
        }
        const int64_t remainUs = haltedAtUs_ + (int64_t)kLingerMs * 1000 - nowUs();
        if (remainUs <= 0) { releaseHeldLocked(); continue; }
        lingerCv_.wait_for(lk, std::chrono::microseconds(remainUs));
    }
}

// Closing the socket first and releasing after is the order BlueZ's own
// clients use: Release() with the fd still open leaves bluetoothd waiting
// on a descriptor nobody is reading. mu_ held, and nothing streaming.
void BluetoothSink::releaseHeldLocked() {
    if (!held_ && transport_.fd < 0) return;
    const int64_t t0 = nowUs();
    if (transport_.fd >= 0) {
        ::close(transport_.fd);
        transport_.fd = -1;
    }
    endpoint_.releaseTransport();
    transport_ = bluez::Transport{};
    held_ = false;
    btLog("Release took %lld ms", (long long)((nowUs() - t0) / 1000));
}

void BluetoothSink::releaseTransport() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        haltLocked();
        releaseHeldLocked();
    }
    cv_.notify_all();
}

}  // namespace ae
