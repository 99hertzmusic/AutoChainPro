// AutoChain Pro: "the first kick of the drop doesn't duck" harness + click measure.
//   AutoChainProDropTest [--verbose] [--wav <dir>]
// Runs the real processor through a song: 2 bars with kicks, an 8-bar breakdown (sidechain silent / riser /
// filtered kick / kick roll), then the drop with full kicks. Checks that the FIRST drop kick ducks fully and on
// time, for many block sizes and for host behaviours (sidechain late, processBlock not called during the
// breakdown, prepareToPlay/reset before the drop, transport stopped + located, loop back to the drop).
// Then measures click energy of every shape on a 45 Hz sine. Exit code 0 = all pass.
#include <juce_audio_utils/juce_audio_utils.h>
#include "../Source/PluginProcessor.h"
#include "ClickMeasure.h"
#include <cmath>
#include <cstdio>
#include <functional>
#include <random>

using P = AutoChainProAudioProcessor;
static int failures = 0, passes = 0;
static bool verbose = false;

static void expect (bool ok, const juce::String& what)
{
    if (! ok || verbose) std::printf ("  [%s] %s\n", ok ? "PASS" : "FAIL", what.toRawUTF8());
    ok ? ++passes : ++failures;
}

struct Head : juce::AudioPlayHead
{
    double bpm = 127.0, ppq = 0.0, sr = 48000.0; bool playing = true; juce::int64 samples = 0;
    bool looping = false; double loopStart = 0, loopEnd = 0;
    juce::Optional<PositionInfo> getPosition() const override
    {
        PositionInfo p; p.setBpm (bpm); p.setPpqPosition (ppq); p.setIsPlaying (playing);
        p.setTimeInSamples (samples); p.setTimeInSeconds ((double) samples / sr);
        p.setIsLooping (looping); if (looping) p.setLoopPoints (LoopPoints { loopStart, loopEnd });
        return p;
    }
};

static void setParam (P& p, const char* id, float plain)
{
    auto* prm = p.apvts.getParameter (id);
    prm->setValueNotifyingHost (prm->convertTo0to1 (plain));
}

// ── Sounds ────────────────────────────────────────────────────────────────────
static float synthKick (double t, double amp = 0.9)
{
    if (t < 0 || t > 0.4) return 0.0f;
    const double f0 = 48.0, f1 = 160.0, k = 30.0;
    const double ph = 2 * juce::MathConstants<double>::pi * (f0 * t + (f1 - f0) * (1 - std::exp (-k * t)) / k);
    return (float) (amp * std::sin (ph) * std::exp (-t / 0.12));
}

static juce::AudioBuffer<float> loadMono (const juce::File& f, double targetSr)
{
    juce::AudioFormatManager fm; fm.registerBasicFormats();
    std::unique_ptr<juce::AudioFormatReader> r (fm.createReaderFor (f));
    if (r == nullptr) return {};
    juce::AudioBuffer<float> raw ((int) r->numChannels, (int) r->lengthInSamples);
    r->read (&raw, 0, (int) r->lengthInSamples, 0, true, true);
    const double ratio = r->sampleRate / targetSr;
    const int n = (int) (raw.getNumSamples() / ratio);
    juce::AudioBuffer<float> out (1, n);
    for (int i = 0; i < n; ++i)
    {
        const double pos = i * ratio; const int a = (int) pos; const float fr = (float) (pos - a);
        float s = 0;
        for (int c = 0; c < raw.getNumChannels(); ++c)
        {
            const float x0 = raw.getSample (c, a), x1 = raw.getSample (c, juce::jmin (a + 1, raw.getNumSamples() - 1));
            s += x0 + (x1 - x0) * fr;
        }
        out.setSample (0, i, s / (float) raw.getNumChannels());
    }
    return out;
}

static const char* kSplice = "/Users/sam/Splice/sounds/packs/";
static juce::AudioBuffer<float> realKick, realRiser;

// ── Song ──────────────────────────────────────────────────────────────────────
enum ScBreak { scSilent = 0, scNoiseRiser, scSubRiser, scFilteredKick, scKickRoll, scRealRiser, scSubRiserLoud, scKickRollRing, scNumBreak };
static const char* scBreakName[] = { "silent", "noise riser", "sub riser", "filtered kick", "kick roll", "real riser", "sub riser -3dB", "roll unchoked" };
// Extreme cases, reported but not required: the drop kick is only ~2 dB above what the sidechain already carries.
static bool informational (int scb) { return scb == scSubRiserLoud || scb == scKickRoll || scb == scKickRollRing; }
// Breakdowns whose sidechain is still sounding when the drop kick lands: a slow-building real kick may be a few ms late.
static bool ringing (int scb) { return scb == scSubRiser || scb == scKickRollRing || scb == scNoiseRiser; }

struct Song
{
    double sr = 48000.0, bpm = 127.0;
    int introBars = 2, breakBars = 8, dropBars = 3;
    int scBreak = scSilent;
    bool mainSilentInBreak = false;  // bass/pad drops out in the breakdown (host may suspend the track)
    bool useRealKick = false;
    std::vector<float> main, sc;     // whole song, mono
    juce::int64 beatLen() const { return (juce::int64) std::llround (60.0 / bpm * sr); }
    double beatSec() const { return 60.0 / bpm; }
    juce::int64 dropStart() const { return (juce::int64) std::llround ((introBars + breakBars) * 4 * 60.0 / bpm * sr); }
    juce::int64 breakStart() const { return (juce::int64) std::llround (introBars * 4 * 60.0 / bpm * sr); }
    juce::int64 total() const { return (juce::int64) std::llround ((introBars + breakBars + dropBars) * 4 * 60.0 / bpm * sr); }

    bool choke = false;   // mono sampler: a new kick cuts the one before (3 ms fade)
    void addKick (double atSec, float amp)
    {
        const auto at = (juce::int64) std::llround (atSec * sr);
        if (choke)
        {
            const auto fade = (juce::int64) (0.003 * sr);
            for (juce::int64 i = 0; at + i < (juce::int64) sc.size(); ++i)
                sc[(size_t) (at + i)] *= i < fade ? 1.0f - (float) i / (float) fade : 0.0f;
        }
        if (useRealKick && realKick.getNumSamples() > 0)
        {
            for (int i = 0; i < realKick.getNumSamples() && at + i < (juce::int64) sc.size(); ++i)
                sc[(size_t) (at + i)] += amp * realKick.getSample (0, i);
        }
        else
            for (juce::int64 i = 0; i < (juce::int64) (0.4 * sr) && at + i < (juce::int64) sc.size(); ++i)
                sc[(size_t) (at + i)] += synthKick ((double) i / sr, amp);
    }

    void build()
    {
        const auto N = total();
        main.assign ((size_t) N, 0.5f);           // DC: out / 0.5 is the gain curve, exactly
        sc.assign ((size_t) N, 0.0f);
        const double beat = beatSec();
        const int introBeats = introBars * 4, breakBeats = breakBars * 4, dropBeats = dropBars * 4;
        for (int b = 0; b < introBeats; ++b) addKick (b * beat, 0.9f);
        auto dropKicks = [&] { choke = scBreak == scKickRoll; for (int b = 0; b < dropBeats; ++b) addKick ((introBeats + breakBeats + b) * beat, 0.9f); choke = false; };
        if (mainSilentInBreak)
            for (auto i = breakStart(); i < dropStart(); ++i) main[(size_t) i] = 0.0f;

        std::mt19937 rng (7);
        std::uniform_real_distribution<float> uni (-1.0f, 1.0f);
        const double t0 = introBeats * beat, tD = (introBeats + breakBeats) * beat;
        const double riserStart = tD - 16 * beat;  // last 4 bars
        switch (scBreak)
        {
            case scNoiseRiser:
            case scSubRiser:
            case scSubRiserLoud:
            {
                double ph = 0;
                for (auto i = (juce::int64) (riserStart * sr); i < dropStart(); ++i)
                {
                    const double x = ((double) i / sr - riserStart) / (tD - riserStart);   // 0..1
                    const float top = scBreak == scSubRiser ? -9.0f : -3.0f;
                    const float amp = juce::Decibels::decibelsToGain ((float) (-40.0 + (40.0 + top) * x));
                    if (scBreak == scNoiseRiser) sc[(size_t) i] += amp * uni (rng);
                    else { ph += (30.0 + 90.0 * x) / sr; sc[(size_t) i] += amp * (float) std::sin (2 * juce::MathConstants<double>::pi * ph); }   // sub sweep 30 -> 120 Hz
                }
                break;
            }
            case scFilteredKick:
            {
                // High-passed kick on every beat (one-pole HP, cutoff 300 Hz), quiet.
                std::vector<float> tmp ((size_t) N, 0.0f);
                std::swap (tmp, sc);
                for (int b = 0; b < breakBeats; ++b) addKick (t0 + b * beat, 0.35f);
                std::swap (tmp, sc);
                const float a = std::exp (-2.0f * juce::MathConstants<float>::pi * 300.0f / (float) sr);
                float prevIn = 0, prevOut = 0;
                for (auto i = breakStart(); i < dropStart(); ++i)
                {
                    const float in = tmp[(size_t) i];
                    const float out = a * (prevOut + in - prevIn); prevIn = in; prevOut = out;
                    sc[(size_t) i] += out;
                }
                break;
            }
            case scKickRoll:
            case scKickRollRing:
            {
                choke = scBreak == scKickRoll;
                // Build-up roll on the kick track: 1/4 (bars 5-6 of the breakdown), 1/8 (bar 7), 1/16 then 1/32 (bar 8),
                // crescendo 0.2 -> 0.8, ends right before the drop.
                const double rollStart = tD - 16 * beat;
                double t = rollStart;
                while (t < tD - 1.0e-6)
                {
                    const double left = tD - t;
                    const double step = left > 8 * beat ? beat : left > 4 * beat ? beat / 2 : left > 2 * beat ? beat / 4 : beat / 8;
                    const float amp = (float) (0.2 + 0.6 * (t - rollStart) / (tD - rollStart));
                    addKick (t, amp);
                    t += step;
                }
                choke = false;
                break;
            }
            case scRealRiser:
            {
                if (realRiser.getNumSamples() == 0) break;
                const auto len = (juce::int64) realRiser.getNumSamples();
                const auto at = dropStart() - len;
                for (juce::int64 i = 0; i < len; ++i) if (at + i >= 0) sc[(size_t) (at + i)] += realRiser.getSample (0, (int) i);
                break;
            }
            default: break;
        }
        dropKicks();
    }
};

// ── Host simulation ──────────────────────────────────────────────────────────
enum HostMode
{
    hostNormal = 0,      // continuous calls, fixed block size
    hostRandomBlocks,    // random block sizes (17..2048), changing every call
    hostScLate,          // sidechain delivers zeros for the first block(s) of the drop, then starts
    hostGapAtDrop,       // processBlock not called from mid-breakdown until exactly the drop (track suspended)
    hostGapEarly,        // ... resumes one block before the drop
    hostGapMidTail,      // ... suspended right after the last intro kick (mid-tail), resumes at the drop
    hostPrepare,         // prepareToPlay right before the drop
    hostReset,           // reset() right before the drop
    hostLocate,          // transport stopped during the breakdown (calls continue, not playing), located + played at the drop
    hostLoop,            // drop loops: after 2 bars the transport jumps back to the drop start (no block split)
    numHostModes
};
static const char* hostName[] = { "normal", "random blocks", "sc late", "gap->drop", "gap->drop-1blk", "gap mid-tail",
                                  "prepare@drop", "reset@drop", "stop+locate", "loop" };

struct Run
{
    std::vector<float> gain;       // per song sample, NaN = not output (or main silent)
    int latency = 0;
    int kickHits = 0;              // sidechain kicks the processor detected
};

static Run runSong (const Song& s, int trig, int shape, int hostMode, int block, float attackMs = 6.0f,
                    std::function<void (P&)> extraSetup = {})
{
    P p;
    { hz::LicenceInfo li; li.kind = hz::LicenceInfo::pro; p.setLicenceInfo (li); }
    { auto L = p.getBusesLayout(); L.inputBuses.getReference (1) = juce::AudioChannelSet::stereo(); p.setBusesLayout (L); }
    Head head; head.bpm = s.bpm; head.sr = s.sr;
    p.setPlayHead (&head);
    p.setRateAndBufferSizeDetails (s.sr, block);
    setParam (p, "trigger", (float) trig);
    setParam (p, "shape", (float) shape);
    setParam (p, "rate", 1.0f);
    setParam (p, "attack", attackMs);
    if (extraSetup) extraSetup (p);
    p.prepareToPlay (s.sr, juce::jmax (block, 2048));
    Run r; r.latency = p.getLatencySamples();
    const auto N = s.total();
    r.gain.assign ((size_t) N, std::numeric_limits<float>::quiet_NaN());

    std::mt19937 rng (1234 + block);
    std::uniform_int_distribution<int> bsDist (17, 2048);
    const auto D = s.dropStart();
    const double beatsPerSample = s.bpm / 60.0 / s.sr;
    juce::AudioBuffer<float> buf (4, 4096);
    juce::MidiBuffer midi;

    // gap region (no calls)
    juce::int64 gapFrom = -1, gapTo = -1;
    if (hostMode == hostGapAtDrop || hostMode == hostGapEarly) { gapFrom = s.breakStart() + s.beatLen() * 4; gapTo = D; }
    if (hostMode == hostGapMidTail) { gapFrom = s.breakStart() - s.beatLen() + (juce::int64) (0.02 * s.sr); gapTo = D; }
    if (hostMode == hostGapEarly) gapTo = D - block;

    auto process = [&] (juce::int64 songPos, int n, bool playing, bool scZero)
    {
        buf.setSize (4, n, false, false, true);
        for (int i = 0; i < n; ++i)
        {
            const auto t = songPos + i;
            const bool live = playing && t >= 0 && t < N;     // stopped transport: the host plays silence
            const float m = live ? s.main[(size_t) t] : 0.0f;
            const float k = (live && ! scZero) ? s.sc[(size_t) t] : 0.0f;
            buf.setSample (0, i, m); buf.setSample (1, i, m); buf.setSample (2, i, k); buf.setSample (3, i, k);
        }
        head.ppq = songPos * beatsPerSample; head.samples = songPos; head.playing = playing;
        p.processBlock (buf, midi);
        for (int i = 0; i < n; ++i)
        {
            const auto t = songPos + i - r.latency;     // host latency compensation: output lines up with song time t
            if (t >= 0 && t < N && s.main[(size_t) t] > 0.0f && playing)
                r.gain[(size_t) t] = buf.getSample (0, i) / s.main[(size_t) t];
        }
    };

    if (hostMode == hostLoop)
    {
        // play the drop for 2 bars, jump back to the drop start, play 2 more bars (measure the first kick after the wrap
        // in a second gain array: overwrite, since the song time repeats).
        juce::int64 pos = 0;
        while (pos < D + 8 * s.beatLen())
        {
            const int n = (int) juce::jmin<juce::int64> (block, D + 8 * s.beatLen() - pos);
            process (pos, n, true, false); pos += n;
        }
        // the wrap: drop gain array before the drop so the analysis sees the post-wrap pass only
        for (auto t = D; t < N; ++t) r.gain[(size_t) t] = std::numeric_limits<float>::quiet_NaN();
        pos = D;
        while (pos < N)
        {
            const int n = (int) juce::jmin<juce::int64> (block, N - pos);
            process (pos, n, true, false); pos += n;
        }
        r.kickHits = p.kickHits.load();
        return r;
    }

    juce::int64 pos = 0;
    int dropBlocks = 0;
    bool didPrepare = false;
    while (pos < N)
    {
        int n = hostMode == hostRandomBlocks ? bsDist (rng) : block;
        n = (int) juce::jmin<juce::int64> (n, N - pos);
        if (gapFrom >= 0 && pos >= gapFrom && pos < gapTo) { pos = gapTo; continue; }   // host not calling
        if (gapFrom >= 0 && pos < gapFrom && pos + n > gapFrom) n = (int) (gapFrom - pos);
        if ((hostMode == hostPrepare || hostMode == hostReset || hostMode == hostLocate) && pos < D && pos + n > D) n = (int) (D - pos);
        if (pos >= D && ! didPrepare)
        {
            didPrepare = true;
            if (hostMode == hostPrepare) p.prepareToPlay (s.sr, juce::jmax (block, 2048));
            if (hostMode == hostReset) p.reset();
        }
        const bool playing = ! (hostMode == hostLocate && pos >= s.breakStart() && pos < D);
        const juce::int64 hostPos = playing ? pos : s.breakStart();      // stopped: position frozen
        const bool scZero = hostMode == hostScLate && pos >= D && dropBlocks < 1;
        if (pos >= D) ++dropBlocks;
        process (hostPos, n, playing, scZero);
        pos += n;
    }
    r.kickHits = p.kickHits.load();
    return r;
}

struct KickResult { float gAtLand; float msToFull; float minIn30; };

// Gain where the kick lands (song time t0, already latency-aligned) and how long until fully ducked.
static KickResult measureKick (const Run& r, juce::int64 t0, double sr)
{
    KickResult k { 1.0f, 999.0f, 1.0f };
    auto g = [&] (juce::int64 t) { return (t >= 0 && t < (juce::int64) r.gain.size()) ? r.gain[(size_t) t] : std::numeric_limits<float>::quiet_NaN(); };
    const float gl = g (t0);
    k.gAtLand = std::isnan (gl) ? 1.0f : gl;
    for (auto t = t0 - (juce::int64) (0.015 * sr); t < t0 + (juce::int64) (0.06 * sr); ++t)
    {
        const float v = g (t);
        if (! std::isnan (v) && v <= 0.1f) { k.msToFull = (float) ((t - t0) * 1000.0 / sr); break; }
    }
    for (auto t = t0; t < t0 + (juce::int64) (0.03 * sr); ++t) { const float v = g (t); if (! std::isnan (v)) k.minIn30 = juce::jmin (k.minIn30, v); }
    return k;
}

// Number of separate ducks (gain falling below 0.5) in [from, to).
static int countDucks (const Run& r, juce::int64 from, juce::int64 to)
{
    int c = 0; bool down = false;
    for (auto t = from; t < to; ++t)
    {
        const float v = r.gain[(size_t) t];
        if (std::isnan (v)) continue;
        if (! down && v < 0.5f) { ++c; down = true; }
        if (down && v > 0.8f) down = false;
    }
    return c;
}

// ── Click measure: a pure sine through TEMPO mode, output lined up with the input ──
static std::vector<float> renderSine (int shape, double freq, double bpm, double sr, int block, float mixPct, float attackMs,
                               std::function<void (P&)> extraSetup = {})
{
    P p;
    { hz::LicenceInfo li; li.kind = hz::LicenceInfo::pro; p.setLicenceInfo (li); }
    Head head; head.bpm = bpm; head.sr = sr; p.setPlayHead (&head);
    p.setRateAndBufferSizeDetails (sr, block);
    setParam (p, "trigger", (float) P::tempo); setParam (p, "shape", (float) shape); setParam (p, "rate", 1.0f);
    setParam (p, "mix", mixPct); setParam (p, "attack", attackMs);
    if (extraSetup) extraSetup (p);
    p.prepareToPlay (sr, block);
    const int lat = p.getLatencySamples();
    const int N = (int) (sr * 4.0);
    std::vector<float> out ((size_t) N, 0.0f);
    juce::AudioBuffer<float> buf (juce::jmax (2, p.getTotalNumInputChannels()), block); juce::MidiBuffer m;
    const double bps = bpm / 60.0 / sr;
    for (int pos = 0; pos < N + lat; pos += block)
    {
        buf.clear();
        for (int i = 0; i < block; ++i)
        {
            const float v = (float) (0.5 * std::sin (2 * juce::MathConstants<double>::pi * freq * (pos + i) / sr));
            buf.setSample (0, i, v); buf.setSample (1, i, v);
        }
        head.ppq = pos * bps; head.samples = pos;
        p.processBlock (buf, m);
        for (int i = 0; i < block; ++i) { const int t = pos + i - lat; if (t >= 0 && t < N) out[(size_t) t] = buf.getSample (0, i); }
    }
    return out;
}

// ── Real kicks and drum-bus sidechains ─────────────────────────────────────────
static juce::Array<juce::File> listSamples (const juce::String& word, int maxCount, const juce::StringArray& reject, bool rejectDirs = false)
{
    juce::Array<juce::File> all;
    for (const auto& e : juce::RangedDirectoryIterator (juce::File (kSplice), true, "*.wav"))
    {
        const auto name = e.getFile().getFileName().toLowerCase();
        if (! name.contains (word)) continue;
        const auto dir = e.getFile().getParentDirectory().getFileName().toLowerCase();   // e.g. ".../kick_loops/"
        bool bad = false; for (auto& r : reject) if (name.contains (r) || (rejectDirs && dir.contains (r))) bad = true;
        if (! bad) all.add (e.getFile());
    }
    struct Cmp { int compareElements (const juce::File& a, const juce::File& b) const { return a.getFullPathName().compare (b.getFullPathName()); } } cmp;
    all.sort (cmp);
    juce::Array<juce::File> out;
    const int step = juce::jmax (1, all.size() / juce::jmax (1, maxCount));
    for (int i = 0; i < all.size() && out.size() < maxCount; i += step) out.add (all[i]);
    return out;
}

static juce::AudioBuffer<float> normalised (juce::AudioBuffer<float> b, float peak)
{
    const float m = b.getMagnitude (0, 0, b.getNumSamples());
    if (m > 0) b.applyGain (peak / m);
    return b;
}

static int onsetOf (const juce::AudioBuffer<float>& b)
{
    const float m = b.getMagnitude (0, 0, b.getNumSamples());
    for (int i = 0; i < b.getNumSamples(); ++i) if (std::abs (b.getSample (0, i)) > 0.02f * m) return i;
    return 0;
}

// Runs main = DC, sidechain = sc through SIDECHAIN mode at block 512, 128 BPM; returns the gain per sample (latency-aligned).
static int lastHits = 0;
static std::vector<float> runSc (const std::vector<float>& sc, double sr, int block = 512, int shape = P::classic)
{
    Song s; s.sr = sr; s.bpm = 128.0; s.main.assign (sc.size(), 0.5f); s.sc = sc;
    s.introBars = 0; s.breakBars = 0; s.dropBars = (int) std::ceil (sc.size() / (sr * 60.0 / 128.0 * 4)) ;
    s.main.resize ((size_t) s.total(), 0.5f); s.sc.resize ((size_t) s.total(), 0.0f);
    auto r = runSong (s, P::kick, shape, hostNormal, block);
    lastHits = r.kickHits;
    return r.gain;
}

struct LibResult { int n = 0, firstOk = 0, grooveOk = 0, grooveN = 0, wrongCount = 0, twoHit = 0; std::vector<float> first, groove; };

static LibResult kickLibrary (double sr, bool print)
{
    LibResult L;
    const auto files = listSamples ("kick", 45, { "loop", "no_kick", "nokick", "free", "stripped", "fill", "drum_l" }, true);
    const double beat = 60.0 / 128.0;
    for (auto& f : files)
    {
        auto k = loadMono (f, sr);
        if (k.getNumSamples() < (int) (0.05 * sr)) continue;
        k = normalised (k, 0.9f);
        const int on = onsetOf (k);
        const int len = juce::jmin (k.getNumSamples(), (int) (beat * sr) - 10);
        std::vector<float> sc ((size_t) (sr * beat * 12), 0.0f);
        std::vector<juce::int64> lands;
        for (int b = 4; b < 12; ++b)                     // a bar of silence, then 2 bars of kicks
        {
            const auto at = (juce::int64) std::llround (b * beat * sr);
            for (int i = 0; i < len && at + i < (juce::int64) sc.size(); ++i) sc[(size_t) (at + i)] += k.getSample (0, i);
            lands.push_back (at + on);
        }
        // A few one-shots hit more than once by design (hardtekk / trap kicks with a second low-end punch 90-250 ms in):
        // ducking each punch is right.
        // Count the sample's own hits played once, alone, and expect that many per kick in the groove.
        int perKick = 1;
        {
            std::vector<float> one ((size_t) (sr * beat * 6), 0.0f);
            const auto at = (juce::int64) std::llround (4 * beat * sr);
            for (int i = 0; i < len && at + i < (juce::int64) one.size(); ++i) one[(size_t) (at + i)] += k.getSample (0, i);
            runSc (one, sr);
            if (lastHits >= 2) { perKick = lastHits; ++L.twoHit; std::printf ("  %s: one-shot with %d low-end punches (multi-hit by design)\n", f.getFileName().toRawUTF8(), lastHits); }
        }
        const auto g = runSc (sc, sr);
        if (perKick == 1 ? lastHits != (int) lands.size() : (lastHits < (int) lands.size() || lastHits > perKick * (int) lands.size())) { ++L.wrongCount; std::printf ("  %s: %d kicks detected, %d played\n", f.getFileName().toRawUTF8(), lastHits, perKick * (int) lands.size()); }
        auto gl = [&] (juce::int64 t) { return std::isnan (g[(size_t) t]) ? 1.0f : g[(size_t) t]; };
        ++L.n;
        const float g1 = gl (lands[0]);
        L.first.push_back (g1); if (g1 <= 0.1f) ++L.firstOk;
        float worst = 0;
        for (size_t i = 1; i < lands.size(); ++i) { const float v = gl (lands[i]); L.groove.push_back (v); ++L.grooveN; if (v <= 0.1f) ++L.grooveOk; worst = juce::jmax (worst, v); }
        if (print) std::printf ("  %-48s first %.3f  groove worst %.3f\n", f.getFileName().substring (0, 48).toRawUTF8(), g1, worst);
    }
    return L;
}

// Drum-bus sidechain: kick on every beat + a real snare/clap on the offbeat "and" of 2 and 4 (same sample peak) + hats.
// Returns extra ducks (snare / hat triggers) over 4 bars, summed over the snares.
static int drumBusFalseDucks (double sr, bool print, int& snaresTested)
{
    const auto snares = listSamples ("snare", 12, { "loop", "roll", "fill" });
    const auto claps  = listSamples ("clap", 8, { "loop", "roll", "fill" });
    juce::Array<juce::File> all (snares); all.addArray (claps);
    const double beat = 60.0 / 128.0;
    int extra = 0; snaresTested = 0;
    std::mt19937 rng (3); std::uniform_real_distribution<float> uni (-1.0f, 1.0f);
    for (auto& f : all)
    {
        auto sn = loadMono (f, sr);
        if (sn.getNumSamples() < (int) (0.03 * sr)) continue;
        sn = normalised (sn, 0.9f);
        ++snaresTested;
        std::vector<float> sc ((size_t) (sr * beat * 18), 0.0f);
        for (int b = 2; b < 18; ++b)
        {
            const auto at = (juce::int64) std::llround (b * beat * sr);
            for (juce::int64 i = 0; i < (juce::int64) (0.4 * sr) && at + i < (juce::int64) sc.size(); ++i) sc[(size_t) (at + i)] += synthKick ((double) i / sr, 0.9);
            if (b % 2 == 1)   // snare on the offbeat after beats 2 and 4
            {
                const auto st = at + (juce::int64) std::llround (beat / 2 * sr);
                for (int i = 0; i < sn.getNumSamples() && st + i < (juce::int64) sc.size(); ++i) sc[(size_t) (st + i)] += sn.getSample (0, i);
            }
            for (int h = 0; h < 2; ++h)  // hats: 30 ms noise bursts, high-passed (first difference)
            {
                const auto ht = at + (juce::int64) std::llround ((h + 0.5) * beat / 2 * sr);
                float prev = 0;
                for (juce::int64 i = 0; i < (juce::int64) (0.03 * sr) && ht + i < (juce::int64) sc.size(); ++i)
                { const float n = uni (rng); sc[(size_t) (ht + i)] += 0.3f * (n - prev) * std::exp (-(float) i / (0.008f * (float) sr)); prev = n; }
            }
        }
        const auto g = runSc (sc, sr);
        const int ducks = countDucks (Run { g, 0 }, (juce::int64) (2 * beat * sr - 0.03 * sr), (juce::int64) g.size());
        const int expected = 16;
        extra += juce::jmax (0, ducks - expected);
        if (print || ducks != expected) std::printf ("  drum bus with %-44s ducks %d (kicks %d)\n", f.getFileName().substring (0, 44).toRawUTF8(), ducks, expected);
    }
    return extra;
}

static void writeWav (const juce::File& f, const std::vector<float>& x, double sr)
{
    f.deleteFile();
    juce::WavAudioFormat w;
    std::unique_ptr<juce::OutputStream> os (f.createOutputStream().release());
    if (os == nullptr) return;
    std::unique_ptr<juce::AudioFormatWriter> wr (w.createWriterFor (os.get(), sr, 1, 24, {}, 0));
    if (wr == nullptr) return;
    os.release();
    const float* ch[] = { x.data() };
    wr->writeFromFloatArrays (ch, 1, (int) x.size());
}

int main (int argc, char** argv)
{
    std::setvbuf (stdout, nullptr, _IOLBF, 0);   // line by line, so a crash still shows how far it got
    juce::ScopedJuceInitialiser_GUI init;
    juce::File wavDir;
    bool clickOnly = false, dropOnly = false, libOnly = false, tuneOnly = false;
    for (int a = 1; a < argc; ++a)
    {
        const juce::String s (argv[a]);
        if (s == "--verbose") verbose = true;
        if (s == "--wav" && a + 1 < argc) wavDir = juce::File (juce::String (argv[++a]));
        if (s == "--click") clickOnly = true;
        if (s == "--drop") dropOnly = true;
        if (s == "--lib") libOnly = true;
        if (s == "--tune") tuneOnly = true;
    }
    const double sr = 48000.0;
    realKick  = loadMono (juce::File (juce::String (kSplice) + "G Tech House/Dropgun_Samples_-_G_Tech_House/One_Shots/Drum_One_Shots/Kicks/DS_GTH_drum_kick_phoenix.wav"), sr);
    realRiser = loadMono (juce::File (juce::String (kSplice) + "Underground Bass House & Garage/CPA_Underground_Bass_House___Garage/UBHG_WAV_LOOPS/UBHG_RISERS_LPS/UBHG_Riser_09.wav"), sr);
    if (realKick.getNumSamples() == 0) std::printf ("(real kick sample not found: synth kick only)\n");

    if (tuneOnly)
    {
        // compact: per breakdown type (block 512, normal host), synth + real kick: first-kick gain, breakdown ducks
        for (int scb = 0; scb < scNumBreak; ++scb)
        {
            std::printf ("%-15s", scBreakName[scb]);
            for (int realK = 0; realK < 2; ++realK)
            {
                Song s; s.scBreak = scb; s.useRealKick = realK; s.bpm = 128.0; s.build();
                const auto run = runSong (s, P::kick, P::classic, hostNormal, 512);
                const auto k1 = measureKick (run, s.dropStart(), sr), k2 = measureKick (run, s.dropStart() + s.beatLen(), sr);
                std::printf ("  %s: 1st %.3f 2nd %.3f ducks %2d", realK ? "real" : "synth", k1.gAtLand, k2.gAtLand,
                             countDucks (run, s.breakStart() + s.beatLen() / 2, s.dropStart() - (juce::int64) (0.03 * sr)));
            }
            std::printf ("\n");
        }
        return 0;
    }

    if (! clickOnly && ! libOnly)
    {
        std::printf ("== First kick of the drop ==\n");
        std::printf ("%-8s %-14s %-16s %-6s %-5s | %8s %8s %8s | %8s | %s\n", "trigger", "breakdown sc", "host", "block", "kick",
                     "g@land", "ms->full", "min30", "2nd g", "breakdown ducks");
        const int blocks[] = { 32, 64, 100, 128, 256, 333, 512, 1024, 1500, 2048 };
        for (int trig : { (int) P::kick, (int) P::tempo })
            for (int scb = 0; scb < scNumBreak; ++scb)
                for (int realK = 0; realK < 2; ++realK)
                    for (int hm = 0; hm < numHostModes; ++hm)
                        for (int bs : blocks)
                        {
                            if (trig == P::tempo && (scb > 0 || realK)) continue;          // the sidechain doesn't matter in TEMPO
                            if (hm == hostRandomBlocks && bs != 512) continue;            // block size is random anyway
                            for (int msb = 0; msb < 2; ++msb)
                            {
                                if (msb && ! (hm == hostNormal || hm == hostGapAtDrop || hm == hostGapMidTail)) continue;
                                Song s; s.scBreak = scb; s.useRealKick = realK; s.mainSilentInBreak = msb || hm == hostGapAtDrop || hm == hostGapEarly || hm == hostGapMidTail;
                                s.bpm = (bs % 3 == 0) ? 124.0 : (bs % 2 == 0 ? 128.0 : 130.0);
                                s.build();
                                const auto run = runSong (s, trig, P::classic, hm, bs);
                                const auto D = s.dropStart();
                                const auto k1 = measureKick (run, D, sr);
                                const auto k2 = measureKick (run, D + s.beatLen(), sr);
                                const int bd = s.mainSilentInBreak ? 0 : countDucks (run, s.breakStart() + s.beatLen() / 2, D - (juce::int64) (0.03 * sr));
                                // scLate: the sidechain data for the first block isn't there; we can only duck once it arrives
                                const bool scLate = hm == hostScLate;
                                // Fully ducked (gain <= 0.1, -20 dB) when the kick lands. The real kick used here is a slow one
                                // (its low end takes ~18 ms to build): after earlier kicks it may reach full a few ms late.
                                bool ok1 = scLate ? (k1.msToFull < (float) (bs * 1000.0 / sr) + 8.0f)
                                                        : (k1.gAtLand <= 0.1f || (realK && ringing (scb) && k1.msToFull <= 12.0f));
                                const bool ok2 = realK ? k2.gAtLand <= 0.3f : k2.gAtLand <= 0.1f;
                                // 1.2.0 ducked ~10 times on the noise riser; now at most 4. Filtered kicks / rolls should duck.
                                const bool okBreak = trig == P::tempo || scb == scFilteredKick || scb == scKickRoll || scb == scKickRollRing
                                                  || bd <= (scb == scNoiseRiser ? 4 : 0);
                                const juce::String what = juce::String::formatted ("%-8s %-14s %-16s %-6d %-5s | %8.3f %8.1f %8.3f | %8.3f | %d",
                                    trig == P::kick ? "SC" : "TEMPO", scBreakName[scb], (juce::String (hostName[hm]) + (msb ? "+bass out" : "")).toRawUTF8(),
                                    bs, realK ? "real" : "synth", k1.gAtLand, k1.msToFull, k1.minIn30, k2.gAtLand, bd);
                                if (verbose || ! (ok1 && ok2 && okBreak)) std::printf ("%s%s\n", what.toRawUTF8(), (ok1 && ok2 && okBreak) ? "" : "   <-- FAIL");
                                if (informational (scb)) { if (verbose) std::printf ("  (info only)\n"); continue; }
                                // after a loop wrap the "first" kick is a groove kick: same bar as the second one
                                if (hm == hostLoop && realK) ok1 = k1.gAtLand <= 0.3f;
                                expect (ok1, "first drop kick ducks: " + what);
                                expect (ok2, "second drop kick ducks: " + what);
                                expect (okBreak, "no false ducks from the breakdown sidechain: " + what);
                            }
                        }
        std::printf ("drop tests: %d pass, %d fail\n", passes, failures);
    }

    if (! clickOnly)
    {
        std::printf ("\n== Real kicks (Splice one-shots): fully ducked (gain <= 0.1) when the kick lands ==\n");
        const auto L = kickLibrary (sr, verbose);
        auto median = [] (std::vector<float> v) { if (v.empty()) return 0.0f; std::sort (v.begin(), v.end()); return v[v.size() / 2]; };
        std::printf ("kicks %d: first kick on time %d/%d, groove kicks on time %d/%d, median gain at landing first %.3f groove %.3f\n",
                     L.n, L.firstOk, L.n, L.grooveOk, L.grooveN, median (L.first), median (L.groove));
        expect (L.n >= 20, "kick library found");
        expect (L.wrongCount == 0, "real kicks: each kick detected exactly once (no double triggers, none missed)");
    expect (L.twoHit <= 2, "real kicks: at most 2 of 45 one-shots count as multi-hit");
        expect (L.firstOk >= (int) (0.9 * L.n), "real kicks: the first kick after silence is fully ducked as it lands (>= 90%)");
        expect (L.grooveOk >= (int) (0.85 * L.grooveN), "real kicks: groove kicks fully ducked as they land (>= 85%)");
        int nSn = 0;
        const int extra = drumBusFalseDucks (sr, verbose, nSn);
        std::printf ("drum bus: %d snares/claps tested, %d extra ducks\n", nSn, extra);
        // 1.2.0: 24 (3 of the 20 snares/claps, whose low end is as big as a kick's, trigger at the default Sensitivity)
        expect (extra <= 24, "drum-bus sidechain: no more snare / clap / hat ducks than 1.2.0");
    }

    if (! dropOnly && ! libOnly)
    {
        // Splatter of the duck on a pure 45 Hz / 60 Hz sine (TEMPO 1/4, 128 BPM, 44.1 kHz, mix 100 %, default knobs),
        // against Kickstart 2 measured the same way (ClickMeasure.h). Classic + Smooth must match or beat it in every
        // band; Hard and Gate in the click bands (> 300 Hz) and within 1 dB on the thump.
        using namespace clickmeasure;
        const double csr = 44100.0;
        std::printf ("\n== Click / splatter (dB re the sine; Kickstart 2: thump %.1f  300-1k %.1f  >1k %.1f) ==\n", kickstartThump45, kickstartMid45, kickstartHigh45);
        std::printf ("%-8s %6s | %9s %9s %9s\n", "shape", "sine", "90-300", "300-1k", ">1k");
        const char* shapes[] = { "classic", "hard", "smooth", "gate", "draw" };
        for (int sh = 0; sh < 4; ++sh)
            for (double f : { 45.0, 60.0 })
            {
                const auto y = renderSine (sh, f, 128.0, csr, 512, 100.0f, 6.0f);
                const auto c = splatterOf (y, csr, 128.0, 0.5);
                std::printf ("%-8s %6.0f | %9.1f %9.1f %9.1f\n", shapes[sh], f, c.thump, c.mid, c.high);
                if (f == 45.0)
                {
                    const bool soft = sh == P::classic || sh == P::smooth;
                    expect (c.thump <= kickstartThump45 + (soft ? 0.0 : 1.0), juce::String (shapes[sh]) + ": 45 Hz thump (90-300 Hz) vs Kickstart 2");
                    expect (c.mid <= kickstartMid45 && c.high <= kickstartHigh45, juce::String (shapes[sh]) + ": 45 Hz click (> 300 Hz) at or below Kickstart 2");
                }
                if (wavDir != juce::File()) { wavDir.createDirectory(); writeWav (wavDir.getChildFile (juce::String ("sine") + juce::String ((int) f) + "-" + shapes[sh] + ".wav"), y, csr); }
            }
        // Still fully ducked when the beat lands (the longer attack starts earlier, inside the lookahead)
        for (int sh = 0; sh < 4; ++sh)
        {
            const auto y = renderSine (sh, 1000.0, 128.0, csr, 512, 100.0f, 6.0f);
            const int beat = (int) std::llround (60.0 / 128.0 * csr);
            float pk = 0; for (int i = 3 * beat - 22; i < 3 * beat + 22; ++i) pk = juce::jmax (pk, std::abs (y[(size_t) i]));
            expect (pk / 0.5f <= 0.02f, juce::String (shapes[sh]) + ": fully ducked (<= -34 dB) right on the beat, gain " + juce::String (pk / 0.5f, 4));
        }
    }

    std::printf ("\n%s: %d pass, %d fail\n", failures == 0 ? "ALL PASS" : "FAILURES", passes, failures);
    return failures == 0 ? 0 : 1;
}
