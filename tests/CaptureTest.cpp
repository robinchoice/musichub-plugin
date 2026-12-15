#include "Capture.h"

#include "Check.h"

#include <vector>

namespace
{
struct CaptureDirectory
{
    ~CaptureDirectory() { directory.deleteRecursively(); }

    int numFiles() const { return directory.getNumberOfChildFiles (juce::File::findFiles, "*"); }

    juce::File directory = juce::File::getSpecialLocation (juce::File::tempDirectory)
                               .getNonexistentChildFile ("MusicHubCapture", "");
};

// Distinct 24-bit values, so the file must hold exactly these samples
int sampleValue (int channel, int index)
{
    return ((index * 7919 + channel * 104729) % (1 << 23)) - (1 << 22);
}

void fillBlock (juce::AudioBuffer<float>& block, int firstIndex)
{
    for (int ch = 0; ch < block.getNumChannels(); ++ch)
        for (int i = 0; i < block.getNumSamples(); ++i)
            block.setSample (ch, i, (float) sampleValue (ch, firstIndex + i) / (float) (1 << 23));
}

void testOfflineBounce (int numChannels, double sampleRate)
{
    CaptureDirectory dir;
    Capture capture (dir.directory);
    capture.setArmed (true);

    constexpr int blockSize = 512, numBlocks = 40;
    juce::AudioBuffer<float> block (numChannels, blockSize);

    capture.setNonRealtime (true);
    for (int b = 0; b < numBlocks; ++b)
    {
        fillBlock (block, b * blockSize);
        capture.process (block, numChannels, sampleRate, true);
    }
    check (capture.isRecording(), "an armed offline render records");
    capture.setNonRealtime (false);

    const auto recording = capture.takeFinished();
    check (! capture.isRecording() && ! capture.isArmed(), "handoff ends the capture and disarms");
    check (recording.has_value() && recording->error.isEmpty(), "the capture is handed over");
    if (! recording.has_value() || recording->error.isNotEmpty())
        return;
    checkNear (recording->seconds, numBlocks * blockSize / sampleRate, 1e-9, "recorded length");
    check (recording->file.getFileExtension() == ".flac" && recording->file.isAChildOf (dir.directory), "FLAC in the captures directory");

    juce::FlacAudioFormat flac;
    std::unique_ptr<juce::AudioFormatReader> reader (flac.createReaderFor (recording->file.createInputStream().release(), true));
    check (reader != nullptr, "the file reads as FLAC");
    if (reader == nullptr)
        return;
    check (reader->bitsPerSample == 24 && (int) reader->numChannels == numChannels
           && std::abs (reader->sampleRate - sampleRate) < 0.5, "24 bit, host rate, output channels");
    check (reader->lengthInSamples == numBlocks * blockSize, "every sample of every block");

    const int length = numBlocks * blockSize;
    std::vector<std::vector<int>> data ((size_t) numChannels, std::vector<int> ((size_t) length));
    std::vector<int*> channels;
    for (auto& c : data)
        channels.push_back (c.data());
    reader->read (channels.data(), numChannels, 0, length, false);

    bool exact = true;
    for (int ch = 0; ch < numChannels; ++ch)
        for (int i = 0; i < length; ++i)
            exact = exact && (data[(size_t) ch][(size_t) i] >> 8) == sampleValue (ch, i);
    check (exact, "the file holds exactly the input samples");
}

void testNothingWithoutSwitch()
{
    CaptureDirectory dir;
    Capture capture (dir.directory);
    juce::AudioBuffer<float> block (2, 256);
    fillBlock (block, 0);

    capture.setNonRealtime (true);
    for (int b = 0; b < 10; ++b)
        capture.process (block, 2, 48000.0, true);
    capture.setNonRealtime (false);
    check (! capture.takeFinished().has_value() && dir.numFiles() == 0, "unarmed offline render writes no file");

    capture.setArmed (true);
    for (int b = 0; b < 10; ++b)
        capture.process (block, 2, 48000.0, false);
    check (! capture.takeFinished().has_value() && dir.numFiles() == 0, "armed realtime playback writes no file");
    check (capture.isArmed(), "and stays armed for the next offline bounce");
}

// Disarming must work until the processor collects the finished file.
void testDisarm()
{
    CaptureDirectory dir;
    Capture capture (dir.directory);
    juce::AudioBuffer<float> block (2, 256);
    fillBlock (block, 0);
    for (int stage = 0; stage < 3; ++stage)
    {
        capture.setArmed (true);
        capture.setNonRealtime (true);
        if (stage >= 1)
            capture.process (block, 2, 48000.0, true);
        if (stage == 2)
            capture.setNonRealtime (false);
        capture.setArmed (false);
        capture.process (block, 2, 48000.0, true);
        capture.setNonRealtime (false);
        check (! capture.isRecording() && ! capture.takeFinished() && dir.numFiles() == 0,
               "disarming drops pending, running and finished bounces before handoff");
    }
}

// A host that stops rendering but never leaves offline mode
void testIdleTimeout()
{
    CaptureDirectory dir;
    Capture capture (dir.directory);
    capture.setArmed (true);
    juce::AudioBuffer<float> block (2, 256);
    fillBlock (block, 0);

    capture.setNonRealtime (true);
    capture.process (block, 2, 44100.0, true);
    const auto now = juce::Time::getMillisecondCounter();
    capture.finishIfIdle (now);
    check (capture.isRecording(), "a short pause keeps recording");
    capture.finishIfIdle (now + Capture::idleTimeoutMs + 1000);
    check (! capture.isRecording(), "two seconds without a block end the capture");
    const auto recording = capture.takeFinished();
    check (recording.has_value() && recording->file.existsAsFile(), "the timed-out capture is handed over");
}

// The large files are sparse. Setting their size allocates no audio data.
void testCleanUp()
{
    CaptureDirectory dir;
    Capture capture (dir.directory);
    capture.setArmed (true);
    capture.setNonRealtime (true);
    juce::AudioBuffer<float> block (2, 256);
    fillBlock (block, 0);
    capture.process (block, 2, 48000.0, true);
    capture.setNonRealtime (false);
    const auto recording = capture.takeFinished();
    check (recording && recording->error.isEmpty(), "recorded a file to protect");
    if (! recording || ! recording->error.isEmpty())
        return;
    const auto now = juce::Time::getCurrentTime();
    recording->file.setLastModificationTime (now - juce::RelativeTime::hours (4));
    const auto old = dir.directory.getChildFile ("old.flac");
    old.replaceWithText ("x");
    old.setLastModificationTime (now - juce::RelativeTime::days (8));
    Capture::cleanUp (dir.directory);
    check (! old.exists() && recording->file.exists(), "only captures older than a week are deleted under the size limit");

    const auto empty = dir.directory.getChildFile ("starting.flac");
    empty.create();
    empty.setLastModificationTime (now - juce::RelativeTime::hours (5));
    std::vector<juce::File> files;
    for (int i = 0; i < 3; ++i)
    {
        const auto f = dir.directory.getChildFile ("capture" + juce::String (i) + ".flac");
        {
            juce::FileOutputStream out (f);
            out.setPosition ((juce::int64) 800 * 1024 * 1024);
            out.truncate();
        }
        f.setLastModificationTime (now - juce::RelativeTime::hours (3 - i));
        files.push_back (f);
    }

    Capture::cleanUp (dir.directory);
    check (empty.exists() && recording->file.exists() && ! files[0].exists() && files[1].exists() && files[2].exists(),
           "beyond 2 GB the oldest closed capture is deleted");
}
} // namespace

void testCapture()
{
    testOfflineBounce (2, 48000.0);
    testOfflineBounce (1, 44100.0);
    testNothingWithoutSwitch();
    testDisarm();
    testIdleTimeout();
    testCleanUp();
}
