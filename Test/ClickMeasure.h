#pragma once
// Click / splatter measure for a ducked pure sine (shared by DropTest and KickstartAB).
// A dry 45 Hz sine has nothing above ~90 Hz, so whatever shows up there is the duck's own sound:
//   90-300 Hz  = the "thump" of the gain dropping,   300 Hz-1 kHz and > 1 kHz = the "click".
// Measured in 1024-point Hann frames (hop 64) across each duck (50 ms before the beat .. 450 ms after),
// loudest frame per band, averaged over 4 beats; dB relative to the sine's power.
#include <juce_dsp/juce_dsp.h>
#include <cmath>
#include <vector>

namespace clickmeasure
{
struct Splatter { double thump = -300, mid = -300, high = -300; };

inline Splatter splatterOf (const std::vector<float>& y, double sr, double bpm, double sineAmp, int firstBeat = 2, int beats = 4)
{
    constexpr int order = 10, N = 1 << order, hop = 64;
    juce::dsp::FFT fft (order);
    std::vector<float> win ((size_t) N), buf ((size_t) 2 * N);
    double wsum = 0;
    for (int i = 0; i < N; ++i) { win[(size_t) i] = 0.5f - 0.5f * std::cos (2.0f * juce::MathConstants<float>::pi * (float) i / (float) N); wsum += (double) win[(size_t) i] * win[(size_t) i]; }
    const double ref = sineAmp * sineAmp / 2.0;
    const int beat = (int) std::llround (60.0 / bpm * sr);
    const double binHz = sr / N;
    Splatter out { 0, 0, 0 };
    for (int b = firstBeat; b < firstBeat + beats; ++b)
    {
        double best[3] = { -300, -300, -300 };
        for (int c = b * beat - (int) (0.05 * sr); c < b * beat + (int) (0.45 * sr); c += hop)
        {
            const int s0 = c - N / 2;
            if (s0 < 0 || s0 + N > (int) y.size()) continue;
            std::fill (buf.begin(), buf.end(), 0.0f);
            for (int i = 0; i < N; ++i) buf[(size_t) i] = y[(size_t) (s0 + i)] * win[(size_t) i];
            fft.performFrequencyOnlyForwardTransform (buf.data(), true);
            double e[3] = { 0, 0, 0 };
            for (int k = 1; k < N / 2; ++k)
            {
                const double f = k * binHz, p = (double) buf[(size_t) k] * buf[(size_t) k] / wsum * 2.0 / N;
                if (f >= 90 && f < 300) e[0] += p; else if (f >= 300 && f < 1000) e[1] += p; else if (f >= 1000) e[2] += p;
            }
            for (int j = 0; j < 3; ++j) best[j] = std::max (best[j], 10.0 * std::log10 (e[j] / ref + 1.0e-30));
        }
        out.thump += best[0] / beats; out.mid += best[1] / beats; out.high += best[2] / beats;
    }
    return out;
}

// Kickstart 2 (default curve, 1/4, Mix 100 %), 45 Hz sine at 0.5, 128 BPM, 44.1 kHz, measured with splatterOf
// by AutoChainProKickstartAB ("compare", 9 Dec 2026). The bar AutoChain's Classic and Smooth have to clear.
constexpr double kickstartThump45 = -16.7, kickstartMid45 = -39.0, kickstartHigh45 = -60.0;
}
