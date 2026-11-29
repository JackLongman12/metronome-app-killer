#include "ClickEngine.h"

#include <android/log.h>
#include <cmath>
#include <ctime>
#include <limits>
#include <thread>

#define LOG_TAG "ClickEngine"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {
using Voice = std::vector<float>;

// Renders [seconds] of audio from a per-sample generator, then NORMALISES it so
// its loudest sample hits exactly [gain]. That way every sound is as loud as it
// can be without distorting, and accent/normal/sub differ only by [gain].
//
// LEARN: perceived "snappiness" comes from the first ~2 ms (the transient).
// A long fade-in softens it, so the ramp is only 0.15 ms: just enough to avoid
// a pop, short enough to keep the click crisp.
template <typename F>
Voice render(int sr, double seconds, float gain, F gen) {
    const int n = static_cast<int>(sr * seconds);
    Voice out(n);
    float peak = 0.0f;
    for (int i = 0; i < n; ++i) {
        const double t = static_cast<double>(i) / sr;
        const double attack = std::min(1.0, t / 0.00015);
        out[i] = static_cast<float>(gen(t) * attack);
        peak = std::max(peak, std::fabs(out[i]));
    }
    if (peak > 0.0f) for (auto& x : out) x *= gain / peak;
    return out;
}

double env(double t, double decayMs) { return std::exp(-t / (decayMs / 1000.0)); }
double sine(double f, double t) { return std::sin(2.0 * M_PI * f * t); }

// Deterministic white noise so every hit sounds identical.
struct Noise {
    uint32_t s = 0x12345678u;
    double next() {
        s = s * 1664525u + 1013904223u;
        return (s >> 8) / 8388608.0 - 1.0;
    }
};

Voice hat(int sr, double decayMs, float gain) {
    Noise n;
    double prev = 0.0;
    return render(sr, 0.12, gain, [&](double t) {
        const double x = n.next();
        const double hp = x - prev;  // crude high-pass: keeps it bright, not hissy-dull
        prev = x;
        return hp * 0.5 * env(t, decayMs);
    });
}

Voice kick(int sr, float gain) {
    double phase = 0.0;
    const double dt = 1.0 / sr;
    return render(sr, 0.25, gain, [&](double t) {
        const double f = 50.0 + 110.0 * std::exp(-t / 0.03);  // pitch sweep 160 -> 50 Hz
        phase += 2.0 * M_PI * f * dt;
        return std::sin(phase) * env(t, 90.0);
    });
}

Voice rim(int sr, double freq, float gain) {
    Noise n;
    return render(sr, 0.08, gain, [&](double t) {
        return 0.6 * sine(freq, t) * env(t, 14.0) + 0.5 * n.next() * env(t, 4.0);
    });
}

Voice cowbell(int sr, double f1, double f2, float gain) {
    return render(sr, 0.2, gain, [&](double t) {
        // two detuned partials with a few odd harmonics, like the classic analog bell
        auto sq = [&](double f) { return sine(f, t) + sine(3 * f, t) / 3.0 + sine(5 * f, t) / 5.0; };
        return 0.4 * (sq(f1) + sq(f2)) * env(t, 55.0);
    });
}

// Sample slots: must match the order of SAMPLE_FILES in Kotlin (SampleLoader.kt).
enum {
    kStickAccent, kStickNormal, kCowbellAccent, kCowbellNormal, kBellAccent, kBellNormal,
    kHatAccent, kHatNormal, kHatSoft, kKick, kRimAccent, kRimNormal,
    kWoodAccent, kWoodNormal, kWoodSoft, kClaveAccent, kClaveNormal, kClaveSoft,
    kAgogoHigh, kAgogoLow, kAgogoSoft, kLogHigh, kLogLow, kLogSoft,
    kTriangleAccent, kTriangleNormal, kClapAccent, kClapNormal, kClapSoft, kSampleCount
};

// Loudness of the first 30 ms of a voice (root-mean-square: the "average power").
double rms30(const Voice& v, int sr) {
    const size_t n = std::min(v.size(), static_cast<size_t>(sr * 0.03));
    if (n == 0) return 0.0;
    double sum = 0.0;
    for (size_t i = 0; i < n; ++i) sum += static_cast<double>(v[i]) * v[i];
    return std::sqrt(sum / n);
}

// Converts a recorded hit to the output sample rate and sets its loudness.
//
// LEARN — why not just normalise the peak like the synthesised sounds: a
// recording's peak says little about how loud it SOUNDS. A hand clap is one
// sharp spike and then almost nothing, so peak-normalised it sounds quiet; a
// cowbell rings at full level, so it sounds loud. Ears follow the average
// power over the first few tens of milliseconds, so we match that (to
// [targetRms], taken from the plain Click) and only cap the peak at 1.0.
//
// LEARN — resampling: the recordings are 44.1 kHz but most phones play at 48 kHz.
// Playing 44.1k samples at 48k would make them 9% shorter and higher-pitched,
// so we compute each output sample by reading "between" two input samples
// (linear interpolation). It's the simplest resampler; for short percussive
// hits it sounds the same as fancy ones.
Voice resample(const std::vector<float>& in, int inRate, int outRate, double targetRms) {
    if (in.empty() || inRate <= 0) return {};
    const double step = static_cast<double>(inRate) / outRate;
    const int n = static_cast<int>((in.size() - 1) / step);
    Voice out(n);
    float peak = 0.0f;
    for (int i = 0; i < n; ++i) {
        const double pos = i * step;
        const size_t k = static_cast<size_t>(pos);
        const double frac = pos - k;
        out[i] = static_cast<float>(in[k] * (1.0 - frac) + in[k + 1] * frac);
        peak = std::max(peak, std::fabs(out[i]));
    }
    const double loud = rms30(out, outRate);
    if (peak <= 0.0f || loud <= 0.0) return out;
    const double scale = std::min(targetRms / loud, 1.0 / peak);
    for (auto& x : out) x = static_cast<float>(x * scale);
    return out;
}

// Each sound: {accent, normal, subdivision}. Order must match Kotlin ClickSound.
std::vector<std::array<Voice, 3>> buildAll(int sr, const std::vector<std::vector<float>>& raw, const std::vector<int>& rates) {
    std::vector<std::array<Voice, 3>> v;
    // A 1.5 ms burst of noise on top of a tone gives it a sharp "tick" onset,
    // which makes the click feel immediate even through phone speakers.
    auto tick = [](double t) {
        static Noise n;
        return t < 0.0015 ? n.next() * (1.0 - t / 0.0015) : 0.0;
    };
    auto tone = [&](double f, double decayMs, float g, double len = 0.09) {
        return render(sr, len, g, [=](double t) { return sine(f, t) * env(t, decayMs) + 0.45 * tick(t); });
    };
    auto wood = [&](double f, double decayMs, float g) {
        return render(sr, 0.1, g, [=](double t) {
            return (0.8 * sine(f, t) + 0.3 * sine(f * 2.76, t)) * env(t, decayMs) + 0.35 * tick(t);
        });
    };
    auto beep = [&](double f, double holdMs, float g) {
        return render(sr, holdMs / 1000.0 + 0.01, g, [=](double t) {
            const double rel = t > holdMs / 1000.0 ? std::max(0.0, 1.0 - (t - holdMs / 1000.0) / 0.01) : 1.0;
            return sine(f, t) * rel;
        });
    };
    // Levels: accent 1.0, normal 0.8, subdivision 0.45 (after normalising).
    v.push_back({tone(1760, 22, 1.0f), tone(1320, 22, 0.8f), tone(1320, 14, 0.45f)});      // Click
    v.push_back({wood(1050, 26, 1.0f), wood(800, 26, 0.8f), wood(800, 18, 0.45f)});        // Woodblock
    v.push_back({beep(1320, 50, 1.0f), beep(880, 50, 0.8f), beep(880, 30, 0.45f)});        // Beep
    v.push_back({tone(2500, 32, 1.0f), tone(2000, 32, 0.8f), tone(2000, 20, 0.45f)});      // Clave
    v.push_back({cowbell(sr, 587, 845, 1.0f), cowbell(sr, 540, 800, 0.8f), cowbell(sr, 540, 800, 0.45f)});  // Cowbell
    v.push_back({hat(sr, 70, 1.0f), hat(sr, 40, 0.8f), hat(sr, 22, 0.45f)});               // Hi-hat
    v.push_back({rim(sr, 1900, 1.0f), rim(sr, 1700, 0.8f), rim(sr, 1700, 0.45f)});         // Rimshot
    v.push_back({kick(sr, 1.0f), hat(sr, 40, 0.8f), hat(sr, 22, 0.45f)});                  // Kick and hat

    // Recorded sounds. If a sample is missing (assets failed to load), fall back
    // to the plain click so nothing goes silent.
    const double clickRms = rms30(v[0][0], sr);  // the plain Click's accent = loudness reference
    auto smp = [&](int slot, float g) {
        Voice r = slot < static_cast<int>(raw.size()) ? resample(raw[slot], rates[slot], sr, clickRms * g) : Voice{};
        return r.empty() ? tone(1320, 22, g) : r;
    };
    v.push_back({smp(kStickAccent, 1.0f), smp(kStickNormal, 0.8f), smp(kStickNormal, 0.45f)});        // Side stick
    v.push_back({smp(kCowbellAccent, 1.0f), smp(kCowbellNormal, 0.8f), smp(kCowbellNormal, 0.45f)});  // Cowbell (recorded)
    v.push_back({smp(kBellAccent, 1.0f), smp(kBellNormal, 0.8f), smp(kBellNormal, 0.45f)});           // Ride bell
    v.push_back({smp(kHatAccent, 1.0f), smp(kHatNormal, 0.8f), smp(kHatSoft, 0.45f)});                // Hi-hat (recorded)
    v.push_back({smp(kKick, 1.0f), smp(kHatNormal, 0.8f), smp(kHatSoft, 0.45f)});                     // Kick and hat (recorded)
    v.push_back({smp(kRimAccent, 1.0f), smp(kRimNormal, 0.8f), smp(kRimNormal, 0.45f)});              // Rimshot (recorded)
    v.push_back({smp(kWoodAccent, 1.0f), smp(kWoodNormal, 0.8f), smp(kWoodSoft, 0.45f)});             // Woodblock (recorded)
    v.push_back({smp(kClaveAccent, 1.0f), smp(kClaveNormal, 0.8f), smp(kClaveSoft, 0.45f)});          // Claves (recorded)
    v.push_back({smp(kAgogoHigh, 1.0f), smp(kAgogoLow, 0.8f), smp(kAgogoSoft, 0.45f)});               // Agogo: high bell on the 1
    v.push_back({smp(kLogHigh, 1.0f), smp(kLogLow, 0.8f), smp(kLogSoft, 0.45f)});                     // Log drum: high on the 1
    v.push_back({smp(kTriangleAccent, 1.0f), smp(kTriangleNormal, 0.8f), smp(kTriangleNormal, 0.45f)}); // Triangle
    v.push_back({smp(kClapAccent, 1.0f), smp(kClapNormal, 0.8f), smp(kClapSoft, 0.45f)});             // Hand clap
    return v;
}
int64_t monotonicNowNs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}
}  // namespace

ClickEngine::ClickEngine() {
    for (int i = 0; i < kMaxBeats; ++i) beats_[i].store(i == 0 ? kAccent : kNormal);
}

ClickEngine::~ClickEngine() { stop(); }

void ClickEngine::setBeats(const int32_t* states, int count) {
    if (count < 1) count = 1;
    if (count > kMaxBeats) count = kMaxBeats;
    for (int i = 0; i < count; ++i) beats_[i].store(states[i]);
    beatCount_.store(count);
}

void ClickEngine::buildVoices(int sr) { voices_ = buildAll(sr, rawSamples_, rawRates_); }

int ClickEngine::soundCount() { return 20; }

void ClickEngine::setSample(int slot, const float* data, int count, int rate) {
    if (slot < 0 || slot >= kSampleCount || count <= 1) return;
    // Same lock as start/stop, so voices are never rebuilt while we write here.
    std::lock_guard<std::mutex> g(lock_);
    if (static_cast<int>(rawSamples_.size()) < kSampleCount) {
        rawSamples_.resize(kSampleCount);
        rawRates_.resize(kSampleCount, 0);
    }
    rawSamples_[slot].assign(data, data + count);
    rawRates_[slot] = rate;
}

void ClickEngine::resetTimeline() {
    barInRound_ = -1 - leadBars_.load();
    round_ = 0;
    frame_ = 0;
    framesToNext_ = 0.0;
    beatIdx_ = 0;
    subPos_ = 0;
    voice_ = nullptr;
    voicePos_ = 0;
    for (auto& e : ring_) {
        e.frame.store(-1);
        e.packed.store(-1);
    }
    ringCount_.store(0);
}

namespace {
// AAudio is a C API: it calls plain functions with a "user data" pointer, which
// is our engine. These hop from there into the member functions.
aaudio_data_callback_result_t dataTrampoline(AAudioStream* s, void* user, void* data, int32_t n) {
    return static_cast<ClickEngine*>(user)->onAudioReady(s, static_cast<float*>(data), n);
}
void errorTrampoline(AAudioStream* s, void* user, aaudio_result_t err) {
    static_cast<ClickEngine*>(user)->onStreamError(s, err);
}
}  // namespace

bool ClickEngine::openStream() {
    AAudioStreamBuilder* b = nullptr;
    if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return false;
    AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_EXCLUSIVE);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_FLOAT);
    AAudioStreamBuilder_setChannelCount(b, 1);
    // Usage and content type only exist from Android 9; older phones skip them.
    if (__builtin_available(android 28, *)) {
        AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_MEDIA);
        AAudioStreamBuilder_setContentType(b, AAUDIO_CONTENT_TYPE_SONIFICATION);
    }
    AAudioStreamBuilder_setDataCallback(b, dataTrampoline, this);
    AAudioStreamBuilder_setErrorCallback(b, errorTrampoline, this);

    AAudioStream* raw = nullptr;
    aaudio_result_t r = AAudioStreamBuilder_openStream(b, &raw);
    AAudioStreamBuilder_delete(b);
    if (r != AAUDIO_OK || raw == nullptr) {
        LOGE("openStream failed: %s", AAudio_convertResultToText(r));
        return false;
    }
    std::shared_ptr<AAudioStream> s(raw, [](AAudioStream* p) { AAudioStream_close(p); });
    const int sr = AAudioStream_getSampleRate(raw);
    sampleRate_.store(sr);
    buildVoices(sr);
    resetTimeline();
    // Two bursts is the usual sweet spot between latency and glitch safety.
    AAudioStream_setBufferSizeInFrames(raw, AAudioStream_getFramesPerBurst(raw) * 2);
    stream_ = s;
    r = AAudioStream_requestStart(raw);
    if (r != AAUDIO_OK) {
        LOGE("requestStart failed: %s", AAudio_convertResultToText(r));
        stream_.reset();
        return false;
    }
    LOGI("stream open: %d Hz, burst %d", sr, AAudioStream_getFramesPerBurst(raw));
    return true;
}

bool ClickEngine::start(bool clicks) {
    std::lock_guard<std::mutex> g(lock_);
    if (running_.load()) {
        // Stream already open ("warm"): starting is instant, no device setup.
        if (clicks && !clicksEnabled_.load()) rewind_.store(true);
        clicksEnabled_.store(clicks);
        return true;
    }
    clicksEnabled_.store(clicks);
    running_.store(true);
    if (!openStream()) {
        running_.store(false);
        return false;
    }
    return true;
}

void ClickEngine::stop() {
    std::lock_guard<std::mutex> g(lock_);
    running_.store(false);
    if (stream_) {
        AAudioStream_requestStop(stream_.get());
        stream_.reset(); // closes it (unless a timestamp read still holds it for a moment)
    }
}

void ClickEngine::onStreamError(AAudioStream* stream, aaudio_result_t error) {
    // Typically DISCONNECTED when headphones/Bluetooth connect or disconnect.
    LOGI("stream error: %s", AAudio_convertResultToText(error));
    // LEARN: AAudio forbids closing or opening a stream on this callback thread,
    // so the reopen happens on a fresh thread of our own.
    std::thread([this, stream] {
        std::lock_guard<std::mutex> g(lock_);
        if (stream_.get() != stream) return; // already stopped or replaced
        stream_.reset();
        if (running_.load()) openStream();
    }).detach();
}

aaudio_data_callback_result_t ClickEngine::onAudioReady(AAudioStream* stream, float* out, int32_t numFrames) {
    const int sr = AAudioStream_getSampleRate(stream);
    int sub = subdivision_.load();
    const double bpm = bpm_.load();
    double interval = sr * 60.0 / (bpm * sub);
    int sound = sound_.load();
    if (sound < 0 || sound >= static_cast<int>(voices_.size())) sound = 0;
    const float vol = volume_.load();
    const bool clicks = clicksEnabled_.load();

    // A fresh start on an already-open stream: begin again from beat 1, now.
    if (rewind_.exchange(false)) {
        beatIdx_ = 0;
        subPos_ = 0;
        framesToNext_ = 0.0;
        barInRound_ = -1 - leadBars_.load(); // count-in bars come first (negative = still counting in)
        round_ = 0;
    }

    const int pv = previewSound_.exchange(-1);
    if (pv >= 0 && pv < static_cast<int>(voices_.size())) {
        voice_ = &voices_[pv][0];
        voiceGain_ = 1.0f;
        voicePos_ = 0;
    }

    for (int i = 0; i < numFrames; ++i) {
        if (clicks && framesToNext_ <= 0.0) {
            const int count = beatCount_.load();
            if (beatIdx_ >= count) beatIdx_ = 0;
            if (subPos_ >= sub) subPos_ = 0;
            int32_t state = beats_[beatIdx_].load();

            if (beatIdx_ == 0 && subPos_ == 0) {
                // A new bar. Speed trainer: take the queued tempo now, on the "1".
                const double next = pendingBpm_.exchange(-1.0);
                if (next > 0.0) bpm_.store(next);
                // Subdivision ladder: take the queued subdivision on the "1" too.
                const int nextSub = pendingSub_.exchange(-1);
                if (nextSub >= 1 && nextSub <= 4) { subdivision_.store(nextSub); sub = nextSub; }
                interval = sr * 60.0 / (bpm_.load() * sub);
                // Polyrhythm: spread N hits evenly over this bar, starting together on the "1".
                polyN_ = polyCount_.load();
                if (polyN_ > 0) {
                    const double lastFrac = lastBeatFraction_.load();
                    const double barFrames = interval * sub * (count - 1 + (lastFrac < 0.999 ? lastFrac : 1.0));
                    polyInterval_ = barFrames / polyN_;
                    polyIdx_ = 0;
                    polyToNext_ = 0.0;
                }
                // Gap click: which bar of the round is this, and is it a silent one?
                const int on = gapOn_.load(), off = gapOff_.load();
                if (on > 0 && off > 0) {
                    int offNow = off + (gapGrow_.load() ? round_ : 0);
                    if (offNow > 8) offNow = 8;
                    if (++barInRound_ >= on + offNow) { barInRound_ = 0; ++round_; }
                    barSilent_ = barInRound_ >= on;
                } else {
                    barInRound_ = -1; round_ = 0; barSilent_ = false;
                }
            }
            if (subPos_ == 0) {
                // Random mutes: a quick xorshift random number (no allocation, safe here).
                beatMuted_ = false;
                const int chance = muteChance_.load();
                if (chance > 0 && beatIdx_ != 0) {
                    rng_ ^= rng_ << 13; rng_ ^= rng_ >> 17; rng_ ^= rng_ << 5;
                    beatMuted_ = static_cast<int>(rng_ % 100u) < chance;
                }
            }
            const bool silent = barSilent_ || beatMuted_;
            if (beatMuted_) state = kMute; // shows as a muted beat on screen

            const bool accented = state == kAccent || state == kStrong;
            // Polyrhythm "only the 1": the normal click keeps just the downbeat.
            const bool polyHush = polyN_ > 0 && polyMainOne_.load() && !(beatIdx_ == 0 && subPos_ == 0);
            if (state == kMute || silent || polyHush) voice_ = nullptr;
            else if (subPos_ != 0) voice_ = &voices_[sound][2];
            else voice_ = &voices_[sound][accented ? 0 : 1];
            // Strong = the accent sound pushed harder into the soft limiter.
            voiceGain_ = (state == kStrong && subPos_ == 0) ? 1.45f : 1.0f;
            voicePos_ = 0;

            if (subPos_ == 0) {
                const int64_t n = ringCount_.load(std::memory_order_relaxed);
                Event& e = ring_[n % kRingSize];
                e.frame.store(frame_ + i, std::memory_order_relaxed);
                e.packed.store((seq_ << 8) | (static_cast<int64_t>(state) << 4) | beatIdx_, std::memory_order_relaxed);
                ringCount_.store(n + 1, std::memory_order_release);
                ++seq_;
            }

            // Advance to the next click.
            const double lastFrac = lastBeatFraction_.load();
            if (beatIdx_ == count - 1 && lastFrac < 0.999) {
                // Decimal numerator (e.g. 3.5/4): the last beat is shortened to
                // `lastFrac` of a beat. It gets a single click (no subdivisions),
                // then the next bar starts early.
                framesToNext_ += interval * sub * lastFrac;
                subPos_ = 0;
                beatIdx_ = 0;
            } else {
                if (++subPos_ >= sub) {
                    subPos_ = 0;
                    beatIdx_ = (beatIdx_ + 1) % count;
                }
                framesToNext_ += interval;
            }
        }
        // Polyrhythm hits (after the main click, so both can start on the same frame)
        if (clicks && polyN_ > 0 && polyIdx_ < polyN_ && polyToNext_ <= 0.0) {
            int ps = polySound_.load();
            if (ps < 0 || ps >= static_cast<int>(voices_.size())) ps = 0;
            voice2_ = &voices_[ps][polyIdx_ == 0 ? 0 : 1];
            voice2Pos_ = 0;
            ++polyIdx_;
            polyToNext_ += polyInterval_;
        }
        float v = 0.0f;
        if (voice_ && voicePos_ < voice_->size()) v = (*voice_)[voicePos_++] * vol * voiceGain_;
        if (voice2_ && voice2Pos_ < voice2_->size()) v += (*voice2_)[voice2Pos_++] * vol * 0.85f;
        // Soft limiter: lifts quieter parts (sounds louder overall) and lets the
        // volume go above 100% without harsh digital clipping.
        out[i] = static_cast<float>(std::tanh(1.4 * v) / std::tanh(1.4));
        // While silent (preview-only stream) hold the countdown at 0 so the first
        // real click lands immediately when clicks are switched on, instead of
        // a backlog of "missed" clicks firing at once.
        if (clicks) { framesToNext_ -= 1.0; polyToNext_ -= 1.0; }
    }
    frame_ += numFrames;
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

int64_t ClickEngine::frameToNs(int64_t frame) {
    std::shared_ptr<AAudioStream> s;
    {
        std::lock_guard<std::mutex> g(lock_);
        s = stream_;
    }
    if (!s) return std::numeric_limits<int64_t>::min();
    const double sr = sampleRate_.load();
    int64_t pos = 0, timeNs = 0;
    if (AAudioStream_getTimestamp(s.get(), CLOCK_MONOTONIC, &pos, &timeNs) == AAUDIO_OK) {
        return timeNs + static_cast<int64_t>((frame - pos) * 1e9 / sr);
    }
    // No timestamp yet (stream just started): estimate from frames written and buffer size.
    const int64_t written = AAudioStream_getFramesWritten(s.get());
    const int64_t buffered = AAudioStream_getBufferSizeInFrames(s.get());
    return monotonicNowNs() + static_cast<int64_t>((frame - (written - buffered)) * 1e9 / sr);
}

int64_t ClickEngine::audibleBeat(int64_t nowNs, int64_t offsetNs) {
    const int64_t count = ringCount_.load(std::memory_order_acquire);
    if (count == 0) return -1;
    // Walk back from newest to find the latest beat already heard.
    for (int64_t k = count - 1; k >= 0 && k > count - kRingSize; --k) {
        const Event& e = ring_[k % kRingSize];
        const int64_t f = e.frame.load(std::memory_order_relaxed);
        if (f < 0) break;
        const int64_t t = frameToNs(f);
        if (t == std::numeric_limits<int64_t>::min()) return -1;
        if (t + offsetNs <= nowNs) return e.packed.load(std::memory_order_relaxed);
    }
    return -1;
}

int64_t ClickEngine::nearestBeatOffset(int64_t tapNs) {
    const int64_t count = ringCount_.load(std::memory_order_acquire);
    int64_t best = std::numeric_limits<int64_t>::min();
    int64_t bestAbs = std::numeric_limits<int64_t>::max();
    for (int64_t k = count - 1; k >= 0 && k > count - kRingSize; --k) {
        const int64_t f = ring_[k % kRingSize].frame.load(std::memory_order_relaxed);
        if (f < 0) break;
        const int64_t t = frameToNs(f);
        if (t == std::numeric_limits<int64_t>::min()) break;
        const int64_t d = tapNs - t;
        const int64_t a = d < 0 ? -d : d;
        if (a < bestAbs) {
            bestAbs = a;
            best = d;
        }
    }
    return best;
}
