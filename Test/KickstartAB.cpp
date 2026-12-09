// AutoChain Pro vs Kickstart 2: offline A/B host.
//   AutoChainProKickstartAB params <outdir>      list Kickstart 2's parameters / programs / state -> <outdir>/kickstart2-params.txt
#include <juce_audio_utils/juce_audio_utils.h>
#include "../Source/PluginProcessor.h"
#include "ClickMeasure.h"
#include <cmath>
#include <cstdio>

static const char* kKickstartPath = "/Library/Audio/Plug-Ins/Components/Kickstart 2.component";

struct Head : juce::AudioPlayHead
{
    double bpm = 128.0, ppq = 0.0, sr = 48000.0; bool playing = true; juce::int64 samples = 0;
    juce::Optional<PositionInfo> getPosition() const override
    {
        PositionInfo p; p.setBpm (bpm); p.setPpqPosition (ppq); p.setIsPlaying (playing);
        p.setTimeInSamples (samples); p.setTimeInSeconds ((double) samples / sr);
        p.setTimeSignature (TimeSignature { 4, 4 });
        p.setPpqPositionOfLastBarStart (std::floor (ppq / 4.0) * 4.0);
        return p;
    }
};

static std::unique_ptr<juce::AudioPluginInstance> loadKickstart (double sr, int block)
{
    juce::AudioPluginFormatManager fm;
    juce::addHeadlessDefaultFormatsToManager (fm);
    juce::OwnedArray<juce::PluginDescription> types;
    for (auto* f : fm.getFormats())
        if (f->getName() == "AudioUnit")
            f->findAllTypesForFile (types, kKickstartPath);
    if (types.isEmpty()) { std::printf ("Kickstart 2 AU not found\n"); return nullptr; }
    juce::String err;
    auto inst = fm.createPluginInstance (*types[0], sr, block, err);
    if (inst == nullptr) std::printf ("Kickstart 2 failed to load: %s\n", err.toRawUTF8());
    return inst;
}

static void listParams (juce::AudioPluginInstance& ks, const juce::File& outFile)
{
    juce::String s;
    s << "Kickstart 2 (" << ks.getPluginDescription().manufacturerName << ", " << ks.getPluginDescription().version << ")\n";
    s << "latency samples: " << ks.getLatencySamples() << "  tail: " << ks.getTailLengthSeconds() << " s\n";
    s << "buses in: " << ks.getBusCount (true) << " out: " << ks.getBusCount (false) << "\n";
    for (int b = 0; b < ks.getBusCount (true); ++b)
        s << "  in bus " << b << ": " << ks.getBus (true, b)->getName() << " " << ks.getBus (true, b)->getCurrentLayout().getDescription()
          << (ks.getBus (true, b)->isEnabled() ? " (on)" : " (off)") << "\n";
    s << "\nParameters (index: name = value [text], steps, default):\n";
    auto params = ks.getParameters();
    for (int i = 0; i < params.size(); ++i)
    {
        auto* p = params[i];
        s << "  " << i << ": " << p->getName (64) << " = " << p->getValue() << " [" << p->getCurrentValueAsText() << "] steps="
          << p->getNumSteps() << " default=" << p->getDefaultValue() << " label=" << p->getLabel() << "\n";
        if (p->getNumSteps() > 1 && p->getNumSteps() <= 32)
        {
            s << "      values:";
            for (int k = 0; k < p->getNumSteps(); ++k)
                s << " " << k << "=" << p->getText ((float) k / (float) (p->getNumSteps() - 1), 32);
            s << "\n";
        }
    }
    s << "\nPrograms: " << ks.getNumPrograms() << "\n";
    for (int i = 0; i < ks.getNumPrograms(); ++i) s << "  " << i << ": " << ks.getProgramName (i) << "\n";
    juce::MemoryBlock mb; ks.getStateInformation (mb);
    s << "\nState (" << (int) mb.getSize() << " bytes):\n";
    const juce::String st = mb.toString();
    s << (st.containsOnly ("\t\r\n !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`abcdefghijklmnopqrstuvwxyz{|}~") ? st : mb.toBase64Encoding()) << "\n";
    outFile.replaceWithText (s);
    std::printf ("%s", s.toRawUTF8());
}

// ── Rendering ────────────────────────────────────────────────────────────────
using Buf = juce::AudioBuffer<float>;
static double SR = 44100.0;
static const int kBlock = 512;
static const Buf* gSidechain = nullptr;   // when set, fed to the sidechain bus (channels 2-3)

// Runs a 2-channel signal through a processor with a 4-channel buffer (main + silent sidechain), playhead from 0.
static Buf renderThrough (juce::AudioProcessor& p, const Buf& in, double bpm, double startPpq = 0.0)
{
    Head head; head.bpm = bpm; head.sr = SR;
    p.setPlayHead (&head);
    p.setRateAndBufferSizeDetails (SR, kBlock);
    p.prepareToPlay (SR, kBlock);
    const int lat = p.getLatencySamples();
    const int N = in.getNumSamples();
    Buf out (2, N); out.clear();
    Buf b (juce::jmax (4, p.getTotalNumInputChannels()), kBlock);
    juce::MidiBuffer m;
    const double bps = bpm / 60.0 / SR;
    for (int pos = 0; pos < N + lat; pos += kBlock)
    {
        b.clear();
        for (int c = 0; c < 2; ++c)
            for (int i = 0; i < kBlock; ++i)
                b.setSample (c, i, pos + i < N ? in.getSample (c, pos + i) : 0.0f);
        if (gSidechain != nullptr && b.getNumChannels() >= 4)
            for (int c = 0; c < 2; ++c)
                for (int i = 0; i < kBlock; ++i)
                    b.setSample (c + 2, i, pos + i < gSidechain->getNumSamples() ? gSidechain->getSample (c % gSidechain->getNumChannels(), pos + i) : 0.0f);
        head.ppq = startPpq + pos * bps; head.samples = pos;
        p.processBlock (b, m);
        for (int c = 0; c < 2; ++c)
            for (int i = 0; i < kBlock; ++i) { const int t = pos + i - lat; if (t >= 0 && t < N) out.setSample (c, t, b.getSample (c, i)); }
    }
    p.releaseResources();
    return out;
}

static void setKs (juce::AudioPluginInstance& ks, const char* name, float v)
{
    for (auto* p : ks.getParameters()) if (p->getName (64) == name) { p->setValueNotifyingHost (v); return; }
    std::printf ("no Kickstart parameter %s\n", name);
}

static void setAc (AutoChainProAudioProcessor& p, const char* id, float plain)
{
    auto* prm = p.apvts.getParameter (id);
    prm->setValueNotifyingHost (prm->convertTo0to1 (plain));
}

static std::unique_ptr<AutoChainProAudioProcessor> makeAc (int shape, float mixPct = 100.0f, bool sidechain = false)
{
    auto p = std::make_unique<AutoChainProAudioProcessor>();
    { hz::LicenceInfo li; li.kind = hz::LicenceInfo::pro; p->setLicenceInfo (li); }
    { auto L = p->getBusesLayout(); L.inputBuses.getReference (1) = juce::AudioChannelSet::stereo(); p->setBusesLayout (L); }
    setAc (*p, "trigger", (float) (sidechain ? AutoChainProAudioProcessor::kick : AutoChainProAudioProcessor::tempo));
    setAc (*p, "rate", 1.0f);  // 1/4
    setAc (*p, "shape", (float) shape);
    setAc (*p, "mix", mixPct);
    return p;
}

static Buf dc (int N) { Buf b (2, N); for (int c = 0; c < 2; ++c) juce::FloatVectorOperations::fill (b.getWritePointer (c), 0.5f, N); return b; }
static Buf sine (double f, int N, float amp = 0.5f)
{
    Buf b (2, N);
    for (int i = 0; i < N; ++i) { const float v = amp * (float) std::sin (2 * juce::MathConstants<double>::pi * f * i / SR); b.setSample (0, i, v); b.setSample (1, i, v); }
    return b;
}
static Buf sawChord (int N)
{
    // G minor pad: G2 Bb2 D3, 2 detuned saws each (additive, band-limited to 8 kHz), slow attack-free sustain
    Buf b (2, N); b.clear();
    const double notes[] = { 98.0, 116.54, 146.83 };
    for (double f0 : notes)
        for (double det : { -0.004, 0.004 })
        {
            const double f = f0 * (1.0 + det);
            const int H = (int) (8000.0 / f);
            for (int i = 0; i < N; ++i)
            {
                double v = 0;
                for (int h = 1; h <= H; ++h) v += std::sin (2 * juce::MathConstants<double>::pi * f * h * i / SR) / h;
                const float s = (float) (0.06 * v);
                b.addSample (det < 0 ? 0 : 1, i, s);
            }
        }
    return b;
}
static Buf loadWav (const juce::File& f)
{
    juce::AudioFormatManager fm; fm.registerBasicFormats();
    std::unique_ptr<juce::AudioFormatReader> r (fm.createReaderFor (f));
    if (r == nullptr) { std::printf ("missing %s\n", f.getFullPathName().toRawUTF8()); return {}; }
    Buf b (2, (int) r->lengthInSamples);
    r->read (&b, 0, (int) r->lengthInSamples, 0, true, true);
    if (std::abs (r->sampleRate - SR) > 1) std::printf ("warning: %s is %.0f Hz\n", f.getFileName().toRawUTF8(), r->sampleRate);
    return b;
}

// ── Measures ─────────────────────────────────────────────────────────────────
struct Curve
{
    float depthDb, onsetMs, fullMs, attackMs, rel50Ms, rel90Ms, maxSlope, maxCorner;
};

// Gain curve from a DC render: g = out / in. Times are ms relative to the beat (beat 2 of the render, averaged over beats 2..5).
static Curve curveOf (const Buf& out, double bpm, std::vector<float>* oneBeat = nullptr)
{
    const int beat = (int) std::llround (60.0 / bpm * SR);
    Curve c {};
    std::vector<double> g ((size_t) beat + beat / 2, 0.0);
    for (int b = 2; b < 6; ++b)
        for (int i = 0; i < (int) g.size(); ++i)
        {
            const int t = b * beat - beat / 4 + i;            // from 1/4 beat before the beat
            g[(size_t) i] += out.getSample (0, juce::jmin (t, out.getNumSamples() - 1)) / 0.5 / 4.0;
        }
    const int zero = beat / 4;
    auto ms = [&] (int i) { return (float) ((i - zero) * 1000.0 / SR); };
    int iMin = zero - beat / 8;
    for (int i = zero - beat / 8; i < zero + beat / 2; ++i) if (g[(size_t) i] < g[(size_t) iMin]) iMin = i;
    const double gmin = g[(size_t) iMin];
    c.depthDb = juce::Decibels::gainToDecibels ((float) juce::jmax (1.0e-6, gmin), -120.0f);
    int on = iMin; while (on > 0 && g[(size_t) on - 1] < 0.98) --on;
    const double fullLevel = gmin + 0.02 * (1.0 - gmin);
    int full = on; while (full < iMin && g[(size_t) full] > fullLevel) ++full;
    c.onsetMs = ms (on); c.fullMs = ms (full); c.attackMs = c.fullMs - c.onsetMs;
    int r50 = iMin; while (r50 < (int) g.size() - 1 && g[(size_t) r50] < 0.5) ++r50;
    int r90 = r50;  while (r90 < (int) g.size() - 1 && g[(size_t) r90] < 0.9) ++r90;
    c.rel50Ms = ms (r50); c.rel90Ms = ms (r90);
    // shape: max slope (gain per ms) and max corner (|2nd difference| per ms^2) over the whole beat
    const double k = SR / 1000.0;
    for (int i = 1; i + 1 < (int) g.size() && i < zero + beat; ++i)
    {
        c.maxSlope  = juce::jmax (c.maxSlope, (float) (std::abs (g[(size_t) i + 1] - g[(size_t) i - 1]) / 2.0 * k));
        c.maxCorner = juce::jmax (c.maxCorner, (float) (std::abs (g[(size_t) i + 1] - 2 * g[(size_t) i] + g[(size_t) i - 1]) * k * k));
    }
    if (oneBeat) { oneBeat->clear(); for (auto v : g) oneBeat->push_back ((float) v); }
    return c;
}

// Energy above 1 kHz (4th-order HP) in dB relative to refRms.
static double hfDb (const Buf& y, int from, int len, double refRms)
{
    juce::dsp::IIR::Filter<float> h1, h2;
    h1.coefficients = h2.coefficients = juce::dsp::IIR::Coefficients<float>::makeHighPass (SR, 1000.0f);
    double acc = 0;
    for (int i = juce::jmax (0, from - (int) (0.03 * SR)); i < juce::jmin (y.getNumSamples(), from + len); ++i)
    {
        const float v = h2.processSample (h1.processSample (y.getSample (0, i)));
        if (i >= from) acc += (double) v * v;
    }
    return 10.0 * std::log10 (juce::jmax (1.0e-30, acc / len) / (refRms * refRms));
}

struct Click { double onsetDb, worstDb, splatterDb; };
static Click clickOf (const Buf& y, double bpm, double refRms)
{
    const int beat = (int) std::llround (60.0 / bpm * SR), win = (int) (0.02 * SR);
    Click c { -300, -300, -300 };
    double acc = 0;
    for (int b = 2; b < 6; ++b)
    {
        double best = -300;   // loudest 20 ms window that starts between 20 ms before and 10 ms after the beat
        for (int s = b * beat - (int) (0.02 * SR); s <= b * beat + (int) (0.01 * SR); s += win / 8) best = juce::jmax (best, hfDb (y, s, win, refRms));
        acc += std::pow (10.0, best / 10.0);
    }
    c.onsetDb = 10.0 * std::log10 (acc / 4.0);
    for (int s = 2 * beat - win; s < 6 * beat; s += win / 4) c.worstDb = juce::jmax (c.worstDb, hfDb (y, s, win, refRms));
    c.splatterDb = hfDb (y, 2 * beat, 4 * beat, refRms);
    return c;
}

static void writeWav (const juce::File& f, const Buf& b, float gain = 1.0f)
{
    f.deleteFile();
    Buf x (b); x.applyGain (gain);
    juce::WavAudioFormat w;
    std::unique_ptr<juce::OutputStream> os (f.createOutputStream().release());
    std::unique_ptr<juce::AudioFormatWriter> wr (w.createWriterFor (os.get(), SR, 2, 24, {}, 0));
    if (wr == nullptr) return;
    os.release();
    wr->writeFromAudioSampleBuffer (x, 0, x.getNumSamples());
}

static double rmsOf (const Buf& b, int from = 0)
{
    double acc = 0; int n = 0;
    for (int c = 0; c < b.getNumChannels(); ++c) for (int i = from; i < b.getNumSamples(); ++i) { acc += (double) b.getSample (c, i) * b.getSample (c, i); ++n; }
    return std::sqrt (acc / juce::jmax (1, n));
}

int main (int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI init;
    if (argc < 3) { std::printf ("usage: %s params <outdir>\n", argv[0]); return 2; }
    const juce::String cmd (argv[1]);
    const juce::File outDir { juce::String (argv[2]) };
    outDir.createDirectory();
    auto ks = loadKickstart (SR, kBlock);
    if (ks == nullptr) return 1;
    if (cmd == "params") { listParams (*ks, outDir.getChildFile ("kickstart2-params.txt")); return 0; }

    if (cmd == "curves")
    {
        // Every Kickstart curve x loop length, at 128 BPM, on DC.
        const double bpm = 128.0; const int N = (int) (SR * 60.0 / bpm * 8);
        juce::String csv;
        std::printf ("%-5s %-4s %8s %8s %8s %8s %8s %8s %9s %10s   period\n", "wave", "len", "depthdB", "onset", "full", "attack", "rel50", "rel90", "maxSlope", "maxCorner");
        for (int len = 0; len < 4; ++len)
            for (int w = 0; w < 16; ++w)
            {
                setKs (*ks, "Loop Length", len / 3.0f); setKs (*ks, "Used Wave", w / 15.0f); setKs (*ks, "Mix", 1.0f); setKs (*ks, "Band On", 0.0f);
                auto y = renderThrough (*ks, dc (N), bpm);
                // period: distance between the two deepest points in beats 2..6
                std::vector<float> one;
                const auto c = curveOf (y, bpm, &one);
                int m1 = (int) (SR * 60 / bpm * 2), best = m1;
                for (int i = m1; i < m1 + (int) (SR * 60 / bpm * 4); ++i) if (y.getSample (0, i) < y.getSample (0, best)) best = i;
                int best2 = best + (int) (SR * 60 / bpm / 8) ; int b2 = best2;
                for (int i = best2; i < juce::jmin (N, best + (int) (SR * 60 / bpm * 4.2)); ++i) if (y.getSample (0, i) < y.getSample (0, b2) - 1e-4f) b2 = i;
                std::printf ("%-5d %-4d %8.1f %8.1f %8.1f %8.1f %8.1f %8.1f %9.4f %10.5f   %.3f beats\n", w, len, c.depthDb, c.onsetMs, c.fullMs, c.attackMs, c.rel50Ms, c.rel90Ms,
                             c.maxSlope, c.maxCorner, (b2 - best) / (SR * 60 / bpm));
                csv << "ks w" << w << " len" << len;
                for (size_t i = 0; i < one.size(); i += 22) csv << "," << one[i];
                csv << "\n";
            }
        outDir.getChildFile ("kickstart2-curves.csv").replaceWithText (csv);
        return 0;
    }

    if (cmd == "firstbeat")
    {
        // Does the FIRST beat after a transport start / locate / host gap duck? Kickstart 2 and AutoChain Pro (TEMPO).
        const double bpm = 128.0; const int beat = (int) std::llround (SR * 60.0 / bpm);
        const double bps = bpm / 60.0 / SR;
        auto runCase = [&] (juce::AudioProcessor& p, int mode) -> float
        {
            Head head; head.bpm = bpm; head.sr = SR; p.setPlayHead (&head);
            p.setRateAndBufferSizeDetails (SR, kBlock); p.prepareToPlay (SR, kBlock);
            const int lat = p.getLatencySamples();
            Buf b (juce::jmax (4, p.getTotalNumInputChannels()), kBlock); juce::MidiBuffer m;
            const juce::int64 drop = (juce::int64) beat * 40;          // bar 11
            std::vector<float> g;                                     // output gain from the drop on
            auto block = [&] (juce::int64 pos, bool playing, bool record)
            {
                b.clear(); for (int c = 0; c < 2; ++c) for (int i = 0; i < kBlock; ++i) b.setSample (c, i, 0.5f);
                head.ppq = pos * bps; head.samples = pos; head.playing = playing;
                p.processBlock (b, m);
                if (record) for (int i = 0; i < kBlock; ++i) { const juce::int64 t = pos + i - lat; if (t >= drop) g.push_back (b.getSample (0, i) / 0.5f); }
            };
            juce::int64 pos = 0;
            if (mode == 1) { while (pos < beat * 8) { block (pos, true, false); pos += kBlock; } pos = drop; }                // gap: no calls, resume at the drop
            if (mode == 2) { while (pos < beat * 8) { block (pos, true, false); pos += kBlock; } pos = drop - kBlock; }       // resume one block early
            if (mode == 3) { for (int k = 0; k < 50; ++k) block (beat * 8, false, false); pos = drop; }                   // stopped, then play from the drop
            if (mode == 4) { while (pos < beat * 8) { block (pos, true, false); pos += kBlock; } p.reset(); pos = drop; }   // reset() then resume
            const juce::int64 end = drop + beat * 2;
            while (pos < end + lat + kBlock) { block (pos, true, true); pos += kBlock; }
            p.releaseResources();
            // gain at the first beat (the drop) and the deepest point within 40 ms after it
            float deepest = 1.0f; for (int i = 0; i < (int) (0.04 * SR) && i < (int) g.size(); ++i) deepest = juce::jmin (deepest, g[(size_t) i]);
            float deep2 = 1.0f; for (int i = beat; i < beat + (int) (0.04 * SR) && i < (int) g.size(); ++i) deep2 = juce::jmin (deep2, g[(size_t) i]);
            std::printf ("  first beat: gain at beat %.3f, deepest in 40 ms %.3f | second beat deepest %.3f\n", g.empty() ? -1.0f : g[0], deepest, deep2);
            return deepest;
        };
        const char* modes[] = { "play from the drop (fresh)", "host gap, resumes at the drop", "host gap, resumes 1 block early", "stopped, then play at the drop", "reset() then resume at the drop" };
        for (int mode = 0; mode < 5; ++mode)
        {
            std::printf ("%s\n Kickstart 2:", modes[mode]);
            setKs (*ks, "Loop Length", 1 / 3.0f); setKs (*ks, "Used Wave", 0.0f); setKs (*ks, "Mix", 1.0f);
            runCase (*ks, mode);
            std::printf (" AutoChain Pro:");
            auto ac = makeAc (0); runCase (*ac, mode);
        }
        return 0;
    }

    if (cmd == "kstrigger")
    {
        // Does Kickstart 2 follow a sidechain? Kicks offset 100 ms from the grid, transport playing / stopped.
        const double bpm = 128.0; const int N = (int) std::llround (SR * 60.0 / bpm * 8);
        Buf kicks (2, N); kicks.clear();
        const int beat = (int) std::llround (SR * 60.0 / bpm);
        for (int at = (int) (0.1 * SR); at < N; at += beat)
            for (int i = 0; i < (int) (0.3 * SR) && at + i < N; ++i)
            { const double t = i / SR; const float v = (float) (0.9 * std::sin (2 * juce::MathConstants<double>::pi * (48 * t + 112 * (1 - std::exp (-30 * t)) / 30)) * std::exp (-t / 0.12)); kicks.setSample (0, at + i, v); kicks.setSample (1, at + i, v); }
        setKs (*ks, "Loop Length", 1 / 3.0f); setKs (*ks, "Used Wave", 0.0f); setKs (*ks, "Mix", 1.0f);
        gSidechain = &kicks;
        auto y = renderThrough (*ks, dc (N), bpm);
        gSidechain = nullptr;
        for (int b = 1; b < 5; ++b)
        {
            int iMin = b * beat - beat / 2;
            for (int i = b * beat - beat / 2; i < b * beat + beat / 2; ++i) if (y.getSample (0, i) < y.getSample (0, iMin)) iMin = i;
            std::printf ("beat %d: deepest at %+.1f ms from the grid, gain %.3f\n", b, (iMin - b * beat) * 1000.0 / SR, y.getSample (0, iMin) / 0.5f);
        }
        return 0;
    }

    if (cmd == "splat")
    {
        // splat <dir>: ClickMeasure on every sine45-*.wav / sine60-*.wav already rendered there (e.g. the 1.2.0 renders)
        for (const auto& e : juce::RangedDirectoryIterator (outDir, false, "sine*.wav"))
        {
            const auto b = loadWav (e.getFile());
            std::vector<float> v ((size_t) b.getNumSamples()); for (int i = 0; i < b.getNumSamples(); ++i) v[(size_t) i] = b.getSample (0, i);
            const auto s = clickmeasure::splatterOf (v, SR, 128.0, 0.5);
            std::printf ("%-36s thump %6.1f  mid %6.1f  high %6.1f\n", e.getFile().getFileName().toRawUTF8(), s.thump, s.mid, s.high);
        }
        return 0;
    }
    if (cmd == "compare")
    {
        // compare <outdir> <tag>: Kickstart 2 (default curve, 1/4, mix 100) vs AutoChain Pro shapes (TEMPO 1/4, 128 BPM)
        const juce::String tag = argc > 3 ? juce::String (argv[3]) : juce::String ("now");
        const auto dir = outDir.getChildFile (tag); dir.createDirectory();
        const double bpm = 128.0; const int N = (int) std::llround (SR * 60.0 / bpm * 32);   // 8 bars
        const juce::String loops = "/Users/sam/Splice/sounds/packs/Twitch - Tech House/Twitch_-_Tech_House_-_Zenhiser/loops/";
        Buf bass = loadWav (juce::File (loops + "bass_synth_loops/ZEN_TWIT_128_bass_synth_loop_gord_Gm.wav"));
        Buf chords = loadWav (juce::File (loops + "synth_loops/chord_synth_loops/ZEN_TWIT_128_chord_synth_loop_push_Gm.wav"));
        Buf tops = loadWav (juce::File (loops + "drum_loops/drum_top_loops/ZEN_TWIT_128_drum_top_loop_jota.wav"));
        auto fit = [N] (const Buf& b) { Buf x (2, N); x.clear(); for (int c = 0; c < 2; ++c) x.copyFrom (c, 0, b, c % b.getNumChannels(), 0, juce::jmin (N, b.getNumSamples())); return x; };
        bass = fit (bass); chords = fit (chords); tops = fit (tops);
        Buf mixb (2, N); mixb.clear();
        for (int c = 0; c < 2; ++c) { mixb.addFrom (c, 0, bass, c, 0, N, 0.6f); mixb.addFrom (c, 0, chords, c, 0, N, 0.5f); mixb.addFrom (c, 0, tops, c, 0, N, 0.5f); }

        struct Mat { const char* name; Buf b; };
        std::vector<Mat> mats { { "sine45", sine (45.0, N) }, { "sine60", sine (60.0, N) }, { "sawpad", sawChord (N) }, { "bassloop", bass }, { "fullmix", mixb } };

        struct Proc { juce::String name; std::function<Buf (const Buf&)> run; };
        const char* shapeNames[] = { "classic", "hard", "smooth", "gate" };
        std::vector<Proc> procs;
        procs.push_back ({ "kickstart2", [&] (const Buf& in) { setKs (*ks, "Loop Length", 1 / 3.0f); setKs (*ks, "Used Wave", 0.0f); setKs (*ks, "Mix", 1.0f); setKs (*ks, "Band On", 0.0f); return renderThrough (*ks, in, bpm); } });
        for (int sh = 0; sh < 4; ++sh)
            procs.push_back ({ juce::String ("ac-") + shapeNames[sh], [sh, bpm] (const Buf& in) { auto p = makeAc (sh); return renderThrough (*p, in, bpm); } });
        procs.push_back ({ "ac-classic-mix97", [bpm] (const Buf& in) { auto p = makeAc (0, 97.4f); return renderThrough (*p, in, bpm); } });
        // SIDECHAIN mode: a real tech house kick on every beat feeds the sidechain
        Buf kickTrack (2, N); kickTrack.clear();
        {
            Buf k1 = loadWav (juce::File ("/Users/sam/Splice/sounds/packs/G Tech House/Dropgun_Samples_-_G_Tech_House/One_Shots/Drum_One_Shots/Kicks/DS_GTH_drum_kick_phoenix.wav"));
            const int beat = (int) std::llround (SR * 60.0 / bpm);
            for (int at = 0; at < N; at += beat)
                for (int c = 0; c < 2; ++c) kickTrack.addFrom (c, at, k1, c % k1.getNumChannels(), 0, juce::jmin (k1.getNumSamples(), N - at));
        }
        for (int sh = 0; sh < 4; ++sh)
            procs.push_back ({ juce::String ("ac-sc-") + shapeNames[sh], [sh, bpm, &kickTrack] (const Buf& in) { auto p = makeAc (sh, 100.0f, true); gSidechain = &kickTrack; auto y = renderThrough (*p, in, bpm); gSidechain = nullptr; return y; } });

        juce::String table;
        table << "Gain curve (DC in, ms from the beat). Splatter on a 0.5 sine (ClickMeasure.h, dB re the sine): thump = 90-300 Hz,\n"
                 "mid = 300 Hz-1 kHz, high = > 1 kHz. bassHF = > 1 kHz in the loudest 20 ms at the beat on the bass loop (dB re its RMS).\n";
        table << juce::String::formatted ("%-18s %7s %7s %7s %7s %7s %7s | %7s %7s %7s | %7s %7s %7s | %7s\n", "processor", "depth", "onset", "full", "attack", "rel50", "rel90",
                                          "45thump", "45mid", "45high", "60thump", "60mid", "60high", "bassHF");
        for (auto& pr : procs)
        {
            std::vector<float> one;
            const auto cv = curveOf (pr.run (dc (N)), bpm, &one);
            juce::String curveCsv; for (size_t i = 0; i < one.size(); ++i) curveCsv << (i ? "," : "") << one[i];
            dir.getChildFile ("curve-" + pr.name + ".csv").replaceWithText (curveCsv);
            std::vector<Click> clicks;
            clickmeasure::Splatter sp[2];
            for (auto& m : mats)
            {
                const auto y = pr.run (m.b);
                const double ref = rmsOf (m.b, N / 4);
                // clicks above 1 kHz: for the real loops, subtract what the dry loop already has there (its own HF)
                auto c = clickOf (y, bpm, ref);
                if (juce::String (m.name) == "bassloop" || juce::String (m.name) == "fullmix" || juce::String (m.name) == "sawpad")
                {
                    // dry HF reference in the same windows, scaled by the duck: report the excess
                    const auto d = clickOf (m.b, bpm, ref);
                    c.onsetDb = 10.0 * std::log10 (juce::jmax (1.0e-30, std::pow (10.0, c.onsetDb / 10.0) - 0.0 * std::pow (10.0, d.onsetDb / 10.0)));
                }
                clicks.push_back (c);
                if (juce::String (m.name).startsWith ("sine"))
                {
                    std::vector<float> v ((size_t) y.getNumSamples()); for (int i = 0; i < y.getNumSamples(); ++i) v[(size_t) i] = y.getSample (0, i);
                    sp[juce::String (m.name) == "sine45" ? 0 : 1] = clickmeasure::splatterOf (v, SR, bpm, 0.5);
                }
                writeWav (dir.getChildFile (juce::String (m.name) + "-" + pr.name + ".wav"), y);
            }
            table << juce::String::formatted ("%-18s %7.1f %7.1f %7.1f %7.1f %7.1f %7.1f | %7.1f %7.1f %7.1f | %7.1f %7.1f %7.1f | %7.1f\n",
                                              pr.name.toRawUTF8(), cv.depthDb, cv.onsetMs, cv.fullMs, cv.attackMs, cv.rel50Ms, cv.rel90Ms,
                                              sp[0].thump, sp[0].mid, sp[0].high, sp[1].thump, sp[1].mid, sp[1].high, clicks[3].onsetDb);
        }
        for (auto& m : mats) writeWav (dir.getChildFile (juce::String (m.name) + "-dry.wav"), m.b);
        dir.getChildFile ("table.txt").replaceWithText (table);
        std::printf ("%s", table.toRawUTF8());
        return 0;
    }
    return 0;
}
