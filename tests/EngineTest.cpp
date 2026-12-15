#include <juce_audio_basics/juce_audio_basics.h>

#include "Engine.h"
#include "Loudness.h"

#include "Check.h"

#include <atomic>
#include <memory>
#include <thread>

// EBU Tech 3341: a stereo 1 kHz sine at -23 dBFS reads -23.0 LUFS ± 0.1.
static void testLoudness (double sampleRate)
{
    const int n = (int) (sampleRate * 10);
    juce::AudioBuffer<float> buffer (2, n);
    const float amplitude = juce::Decibels::decibelsToGain (-23.0f);
    for (int i = 0; i < n; ++i)
    {
        const float v = amplitude * (float) std::sin (2.0 * juce::MathConstants<double>::pi * 1000.0 * i / sampleRate);
        buffer.setSample (0, i, v);
        buffer.setSample (1, i, v);
    }
    checkNear (LoudnessMeter::measure (buffer, sampleRate), -23.0, 0.1, "1 kHz sine at -23 dBFS");

    buffer.applyGain (juce::Decibels::decibelsToGain (-10.0f));
    checkNear (LoudnessMeter::measure (buffer, sampleRate), -33.0, 0.1, "same signal 10 dB lower");

    juce::AudioBuffer<float> silence (2, n);
    silence.clear();
    check (std::isinf (LoudnessMeter::measure (silence, sampleRate)), "silence is gated out");
}

// The editor resets and reads the live meter while the audio thread feeds it.
// Readings must stay those of the signal; ThreadSanitizer checks the access.
static void testConcurrentReset()
{
    const double sampleRate = 8000.0;
    juce::AudioBuffer<float> sine (2, 8000);
    const float amplitude = juce::Decibels::decibelsToGain (-20.0f);
    for (int i = 0; i < sine.getNumSamples(); ++i)
    {
        const float v = amplitude * (float) std::sin (2.0 * juce::MathConstants<double>::pi * 1000.0 * i / sampleRate);
        sine.setSample (0, i, v);
        sine.setSample (1, i, v);
    }
    const double expected = LoudnessMeter::measure (sine, sampleRate);

    LoudnessMeter meter;
    meter.prepare (sampleRate);
    std::atomic<bool> done { false };
    std::thread audio ([&]
    {
        const float* channels[2] = { sine.getReadPointer (0), sine.getReadPointer (1) };
        while (! done.load())
            meter.process (channels, 2, sine.getNumSamples());
    });

    bool valid = true;
    for (int i = 0; i < 20000; ++i)
    {
        if (i % 4 == 0)
            meter.reset();
        for (const double value : { meter.integratedLufs(), meter.shortTermLufs() })
            if (! std::isinf (value) && std::abs (value - expected) > 0.5)
                valid = false;
    }
    done.store (true);
    audio.join();
    check (valid, "readings stay valid while the meter resets");
}

// integratedLufs() carries its gating blocks from call to call. Every reading,
// also after a reset, must equal a fresh measurement of the same audio.
static void testIncrementalReads()
{
    const double sampleRate = 8000.0;
    juce::AudioBuffer<float> signal (2, (int) sampleRate * 30);
    juce::Random random (7);
    for (int i = 0; i < signal.getNumSamples(); ++i)
    {
        const int section = (i / 3000) % 5;   // silent, quiet and loud passages for both gates
        const float gain = section == 0 ? 0.0f : section == 1 ? 0.002f : section == 2 ? 0.05f : 0.3f;
        signal.setSample (0, i, gain * (random.nextFloat() * 2.0f - 1.0f));
        signal.setSample (1, i, gain * (random.nextFloat() * 2.0f - 1.0f));
    }

    auto measurePart = [&] (int start, int end)
    {
        juce::AudioBuffer<float> part (signal.getArrayOfWritePointers(), 2, start, end - start);
        return LoudnessMeter::measure (part, sampleRate);
    };

    LoudnessMeter meter;
    meter.prepare (sampleRate);
    bool equal = true;
    int resetAt = 0;
    for (int end = 1000; end <= signal.getNumSamples(); end += 1000)
    {
        if (end == 120000)
        {
            meter.reset();
            resetAt = end - 1000;
        }
        const float* channels[2] = { signal.getReadPointer (0, end - 1000), signal.getReadPointer (1, end - 1000) };
        meter.process (channels, 2, 1000);
        if (meter.integratedLufs() != measurePart (resetAt, end) || meter.integratedLufs() != measurePart (resetAt, end))
            equal = false;
    }
    check (equal, "incremental integrated loudness equals a fresh measurement, before and after a reset");
}

static std::shared_ptr<LoadedAudio> makeRamp (int length)
{
    auto audio = std::make_shared<LoadedAudio>();
    audio->buffer.setSize (2, length);
    for (int i = 0; i < length; ++i)
    {
        audio->buffer.setSample (0, i, (float) i / 1.0e6f);
        audio->buffer.setSample (1, i, -(float) i / 1.0e6f);
    }
    return audio;
}

static bool blockEquals (const juce::AudioBuffer<float>& buffer, float value)
{
    for (int ch = 0; ch < buffer.getNumChannels(); ++ch)
        for (int i = 0; i < buffer.getNumSamples(); ++i)
            if (std::abs (buffer.getSample (ch, i) - value) > 1.0e-6f)
                return false;
    return true;
}

static void fillLive (juce::AudioBuffer<float>& buffer, float value)
{
    for (int ch = 0; ch < buffer.getNumChannels(); ++ch)
        juce::FloatVectorOperations::fill (buffer.getWritePointer (ch), value, buffer.getNumSamples());
}

static void testInterruptedFade()
{
    Engine engine;
    engine.prepare (48000.0, 128);
    juce::AudioBuffer<float> buffer (2, 128);
    auto b = makeRamp (1024);
    fillLive (b->buffer, -0.5f);
    engine.setSlotAudio (1, b);

    engine.setActiveSlot (1);
    fillLive (buffer, 0.5f);
    engine.process (buffer, 0, true, false);
    const float last = buffer.getSample (0, 127);

    engine.setActiveSlot (2);
    fillLive (buffer, 0.5f);
    engine.process (buffer, 128, true, false);
    const double step = 1.0 / engine.getFadeLength();
    checkNear (buffer.getSample (0, 0), last - step, 1.0e-6, "A-B-C continues the mix across the block boundary");

    engine.setActiveSlot (0);
    const double remaining = 1.0 - 128 * step;
    for (int i = 0; i < 4; ++i)
    {
        fillLive (buffer, 0.5f);
        engine.process (buffer, 256 + i * 128, true, false);
        if (i == 0)
            checkNear (buffer.getSample (1, 0), (0.5 - 128 * step) * remaining, 1.0e-6, "return to A keeps its share of the mix");
    }
    checkNear (buffer.getSample (1, 127), 0.5, 1.0e-6, "interrupted fade settles on live");
}

static void testEngine()
{
    const double sampleRate = 48000.0;
    const int block = 512;
    Engine engine;
    engine.prepare (sampleRate, block);

    const int fileLength = (int) sampleRate * 4;
    engine.setSlotAudio (1, makeRamp (fileLength));
    engine.slot (1).offsetSeconds.store (1.0);   // file starts at host second 1

    juce::AudioBuffer<float> buffer (2, block);

    // Live passes through while nothing else is selected
    fillLive (buffer, 0.5f);
    engine.process (buffer, 0, true, false);
    check (blockEquals (buffer, 0.5f), "live passes through on slot A");

    // Switch to B: the crossfade finishes within fadeLength samples
    engine.setActiveSlot (1);
    int64_t host = 24000;   // 0.5 s before the file starts: B is silent here
    fillLive (buffer, 0.5f);
    engine.process (buffer, host, true, false);
    check (std::abs (buffer.getSample (0, 0) - 0.5f) < 0.01f, "fade starts at the live level");
    check (std::abs (buffer.getSample (0, engine.getFadeLength())) < 1.0e-6f, "fade reaches B after fadeLength samples");
    host += block;

    // Run up to the file start and compare sample-exactly
    while (host < 48000 - block)
    {
        fillLive (buffer, 0.5f);
        engine.process (buffer, host, true, false);
        host += block;
    }
    bool exact = true;
    for (int b = 0; b < 20; ++b)
    {
        fillLive (buffer, 0.5f);
        engine.process (buffer, host, true, false);
        for (int i = 0; i < block; ++i)
        {
            const int64_t fileIndex = host + i - 48000;
            const float expected = fileIndex >= 0 ? (float) fileIndex / 1.0e6f : 0.0f;
            if (std::abs (buffer.getSample (0, i) - expected) > 1.0e-7f || std::abs (buffer.getSample (1, i) + expected) > 1.0e-7f)
                exact = false;
        }
        host += block;
    }
    check (exact, "B follows the host position sample-exactly");

    // Past the end of the file B is silent
    fillLive (buffer, 0.5f);
    engine.process (buffer, 48000 + fileLength + 1000, true, false);
    check (blockEquals (buffer, 0.0f), "B is silent after the file ends");

    // Gain: +6 dB trim doubles the output once the smoothing settled
    engine.slot (1).trimDb.store (6.0206f);
    for (int b = 0; b < 10; ++b)
    {
        fillLive (buffer, 0.5f);
        engine.process (buffer, 96000 + b * block, true, false);
    }
    {
        const int64_t pos = 96000 + 10 * block;
        fillLive (buffer, 0.5f);
        engine.process (buffer, pos, true, false);
        const float expected = 2.0f * (float) (pos - 48000) / 1.0e6f;
        checkNear (buffer.getSample (0, 0), expected, 1.0e-5, "trim applies as gain");
    }
    engine.slot (1).trimDb.store (0.0f);

    // Stopped transport and offline renders always return the live signal
    fillLive (buffer, 0.5f);
    engine.process (buffer, 96000, false, false);
    for (int b = 0; b < 4; ++b)
    {
        fillLive (buffer, 0.5f);
        engine.process (buffer, 96000, false, false);
    }
    check (blockEquals (buffer, 0.5f), "stopped transport passes live through");

    engine.process (buffer, 96000, true, false);   // back to B
    for (int b = 0; b < 4; ++b)
    {
        fillLive (buffer, 0.5f);
        engine.process (buffer, 96000, true, true);
    }
    check (blockEquals (buffer, 0.5f), "offline render passes live through");

    // Missing host position: live too
    for (int b = 0; b < 4; ++b)
    {
        fillLive (buffer, 0.5f);
        engine.process (buffer, std::nullopt, true, false);
    }
    check (blockEquals (buffer, 0.5f), "no host position passes live through");

    // Empty slot: silence, no crash
    engine.setActiveSlot (2);
    for (int b = 0; b < 4; ++b)
    {
        fillLive (buffer, 0.5f);
        engine.process (buffer, 96000, true, false);
    }
    check (blockEquals (buffer, 0.0f), "empty slot is silent");

    // Replacing audio keeps the old buffer alive until released
    auto first = engine.getSlotAudio (1);
    engine.setSlotAudio (1, makeRamp (100));
    check (first.use_count() == 2, "replaced audio sits in the release pool");
    first.reset();
    engine.clearReleasePool();
    check (engine.getSlotAudio (1)->buffer.getNumSamples() == 100, "new audio is active");
}

void testCapture();
void testHubSession();

int main()
{
    testLoudness (48000.0);
    testLoudness (44100.0);
    testConcurrentReset();
    testIncrementalReads();
    testEngine();
    testInterruptedFade();
    testCapture();
    testHubSession();

    std::printf ("%s\n", failures == 0 ? "All tests passed" : "Tests failed");
    return failures == 0 ? 0 : 1;
}
