#include "Capture.h"

#include <algorithm>
#include <vector>

#if JUCE_WINDOWS
 #include <windows.h>
#else
 #include <fcntl.h>
 #include <sys/file.h>
 #include <unistd.h>
#endif

namespace
{
constexpr juce::int64 maxDirectoryBytes = (juce::int64) 2 * 1024 * 1024 * 1024;
const auto maxAge = juce::RelativeTime::days (7);

bool deleteIfClosed (const juce::File& file)
{
   #if JUCE_WINDOWS
    return file.deleteFile();
   #else
    const int fd = open (file.getFullPathName().toRawUTF8(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return false;
    const bool removed = flock (fd, LOCK_EX | LOCK_NB) == 0 && file.deleteFile();
    close (fd);
    return removed;
   #endif
}
} // namespace

// Keep the lock across FLAC finalisation, upload and retries, even when the
// host runs other instances in separate processes. Closing releases it.
struct Capture::OpenFile
{
    explicit OpenFile (juce::File path) : name (std::move (path)) {}
    const juce::File name;
   #if JUCE_WINDOWS
    HANDLE handle = CreateFileW (name.getFullPathName().toWideCharPointer(), GENERIC_READ,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    bool opened() const { return handle != INVALID_HANDLE_VALUE; }
    ~OpenFile() { if (opened()) CloseHandle (handle); }
   #else
    int fd = open (name.getFullPathName().toRawUTF8(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    bool opened() const { return fd >= 0 && flock (fd, LOCK_EX | LOCK_NB) == 0; }
    ~OpenFile() { if (fd >= 0) close (fd); }
   #endif
};

Capture::Capture (juce::File dir) : directory (std::move (dir)) {}

Capture::~Capture()
{
    const juce::ScopedLock sl (lock);
    if (writer != nullptr)
        finish();
}

void Capture::setSyncFolder (bool enabled)
{
    const juce::ScopedLock sl (lock);
    syncFolder.store (enabled);
    // Cancel only an unused arm. A started or finished take still belongs to pollBounce.
    if (enabled && writer == nullptr && ! finished)
    {
        pending.store (false);
        armed.store (false);
    }
}

void Capture::setArmed (bool shouldBeArmed)
{
    const juce::ScopedLock sl (lock);
    if (usesSyncFolder())
        return;
    if (! shouldBeArmed && armed.load())
    {
        pending.store (false);
        writer.reset();
        recording.store (false);
        finished.reset();
        discardFile();
    }
    armed.store (shouldBeArmed);
}

void Capture::discardFile()
{
    if (file == nullptr)
        return;
    const auto path = file->name;
    file.reset();
    path.deleteFile();
}

void Capture::setNonRealtime (bool offline)
{
    const juce::ScopedLock sl (lock);
    pending.store (offline && armed.load() && writer == nullptr && ! finished);
    if (! offline && writer != nullptr)
        finish();
}

void Capture::process (const juce::AudioBuffer<float>& buffer, int numChannels, double sampleRate, bool nonRealtime)
{
    // The realtime path: no lock, no allocation, no file access
    if (! nonRealtime || (! pending.load() && ! recording.load()))
        return;

    const int numSamples = buffer.getNumSamples();
    if (numSamples <= 0)
        return;

    const juce::ScopedLock sl (lock);
    if (pending.exchange (false))
        start (numChannels, sampleRate);
    if (writer == nullptr)
        return;

    if (! writer->writeFromFloatArrays (buffer.getArrayOfReadPointers(), numChannels, numSamples))
        writeFailed = true;
    samplesWritten += numSamples;
    recordedSeconds.store ((double) samplesWritten / rate);
    lastBlockMs.store (juce::Time::getMillisecondCounter());
}

void Capture::start (int numChannels, double sampleRate)
{
    rate = sampleRate;
    samplesWritten = 0;
    writeFailed = false;
    recordedSeconds.store (0.0);
    lastBlockMs.store (juce::Time::getMillisecondCounter());

    directory.createDirectory();
    const auto name = "Bounce " + juce::Time::getCurrentTime().formatted ("%Y-%m-%d %H-%M-%S")
                      + " " + juce::Uuid().toString() + ".flac";
    file = std::make_unique<OpenFile> (directory.getChildFile (name));
    if (file->opened())
    {
        std::unique_ptr<juce::OutputStream> stream = file->name.createOutputStream();
        if (stream != nullptr)
            writer = juce::FlacAudioFormat().createWriterFor (stream, juce::AudioFormatWriterOptions{}
                                                                          .withSampleRate (sampleRate)
                                                                          .withNumChannels (numChannels)
                                                                          .withBitsPerSample (24)
                                                                          .withQualityOptionIndex (5));
    }
    else
        file.reset();

    if (writer == nullptr)
    {
        discardFile();
        finished = Recording { {}, 0, "Aufnahme konnte nicht gestartet werden" };
        return;
    }

    recording.store (true);
}

void Capture::finish()
{
    writer.reset();   // writes the FLAC trailer and closes the file
    recording.store (false);

    Recording result { file->name, (double) samplesWritten / rate, {} };
    if (writeFailed || ! file->name.existsAsFile())
    {
        discardFile();
        result = { {}, 0, "Aufnahme konnte nicht geschrieben werden (Speicherplatz?)" };
    }
    finished = result;
}

void Capture::finishIfIdle (juce::uint32 now)
{
    if (! recording.load())
        return;

    const auto last = lastBlockMs.load();
    if (now <= last || now - last <= idleTimeoutMs)
        return;

    const juce::ScopedLock sl (lock);
    if (writer != nullptr && lastBlockMs.load() == last)
        finish();
}

std::optional<Capture::Recording> Capture::takeFinished()
{
    const juce::ScopedLock sl (lock);
    if (finished)
        armed.store (false);
    return std::exchange (finished, std::nullopt);
}

void Capture::cleanUp (const juce::File& dir)
{
    auto files = dir.findChildFiles (juce::File::findFiles, false, "*.flac");
    const auto cutoff = juce::Time::getCurrentTime() - maxAge;

    // Each file's time and size read once, not on every comparison of the sort
    struct Entry
    {
        juce::File file;
        juce::Time modified;
        juce::int64 size;
    };
    std::vector<Entry> left;
    for (const auto& f : files)
    {
        const auto modified = f.getLastModificationTime();
        if (modified < cutoff && deleteIfClosed (f))
            continue;
        left.push_back ({ f, modified, f.getSize() });
    }

    std::sort (left.begin(), left.end(), [] (const auto& a, const auto& b) { return a.modified < b.modified; });

    juce::int64 total = 0;
    for (const auto& e : left)
        total += e.size;

    for (const auto& e : left)
    {
        if (total <= maxDirectoryBytes)
            break;
        if (e.size > 0 && deleteIfClosed (e.file))
            total -= e.size;
    }
}
