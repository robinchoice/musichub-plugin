#include "HubSession.h"

#include <juce_cryptography/juce_cryptography.h>

#include <algorithm>
#include <cmath>

#if JUCE_MAC || JUCE_LINUX
 #include <fcntl.h>
 #include <sys/stat.h>
 #include <unistd.h>
#endif

namespace
{
constexpr auto defaultBaseUrl = "https://hub.pleasance.org";
constexpr auto credentialsFileName = "credentials.json";
constexpr auto sessionExpiredMessage = "Die Anmeldung ist abgelaufen. Bitte neu verbinden.";

juce::String text (const juce::var& object, const char* key)
{
    return object.getProperty (key, juce::var()).toString();
}

std::shared_ptr<LoadedAudio> decodeFile (juce::AudioFormatManager& formats, const juce::File& file, double targetRate,
                                         std::optional<double> knownLufs, juce::String& error)
{
    std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (file));
    if (reader == nullptr)
    {
        error = juce::String::fromUTF8 ("Dateiformat wird nicht unterst\xC3\xBCtzt");
        return nullptr;
    }
    if (reader->lengthInSamples <= 0 || reader->lengthInSamples > std::numeric_limits<int>::max())
    {
        error = "Datei ist leer oder zu lang";
        return nullptr;
    }

    const int numChannels = (int) juce::jlimit (1u, 2u, reader->numChannels);
    const int length = (int) reader->lengthInSamples;
    juce::AudioBuffer<float> source (numChannels, length);
    if (! reader->read (&source, 0, length, 0, true, numChannels > 1))
    {
        error = "Datei konnte nicht gelesen werden";
        return nullptr;
    }

    auto loaded = std::make_shared<LoadedAudio>();
    loaded->integratedLufs = knownLufs.value_or (LoudnessMeter::measure (source, reader->sampleRate));

    if (std::abs (reader->sampleRate - targetRate) < 0.5)
    {
        loaded->buffer = std::move (source);
        return loaded;
    }

    const double ratio = reader->sampleRate / targetRate;
    const int outLength = (int) std::ceil ((double) length / ratio);
    loaded->buffer.setSize (numChannels, outLength);
    for (int ch = 0; ch < numChannels; ++ch)
    {
        juce::LagrangeInterpolator interpolator;
        interpolator.process (ratio, source.getReadPointer (ch), loaded->buffer.getWritePointer (ch), outLength, length, 0);
    }
    return loaded;
}
} // namespace

juce::String HubSession::baseUrlFromEnvironment()
{
    return juce::SystemStats::getEnvironmentVariable ("MUSICHUB_URL", defaultBaseUrl).trimCharactersAtEnd ("/");
}

juce::File HubSession::defaultDataDirectory()
{
    auto base = juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory);
   #if JUCE_MAC
    base = base.getChildFile ("Application Support");
   #endif
    return base.getChildFile ("Music Hub");
}

HubSession::HubSession (juce::String name, juce::String baseUrl, juce::File directory)
    : client (std::make_shared<HubClient> (std::move (baseUrl))), clientName (std::move (name)),
      dataDirectory (std::move (directory))
{
    // Worker threads take weak references to post their results back. The
    // first one creates the shared state, so do that here before they can race.
    masterReference.getSharedPointer (this);

    formats.registerBasicFormats();
    for (auto& w : work)
        w.cancelled = std::make_shared<std::atomic<bool>> (false);

    Capture::cleanUp (capture.getDirectory());
    readCredentials();
    if (login == Login::loggedIn)
        refreshProjects();
}

HubSession::~HubSession()
{
    stopTimer();
    for (auto& w : work)
        w.cancelled->store (true);
    uploadCancelled->store (true);
    client->cancel();
    // Jobs use this session's members until they return, so wait for all of them
    pool.removeAllJobs (true, -1);
    masterReference.clear();
}

void HubSession::run (std::function<void()> job)
{
    pool.addJob ([job = std::move (job)]
    {
        job();
        return juce::ThreadPoolJob::jobHasFinished;
    });
}

void HubSession::later (std::function<void()> fn)
{
    juce::MessageManager::callAsync ([weak = juce::WeakReference<HubSession> (this), fn = std::move (fn)]
    {
        if (weak != nullptr)
            fn();
    });
}

// Login

void HubSession::readCredentials()
{
    const auto json = juce::JSON::parse (dataDirectory.getChildFile (credentialsFileName));
    if (text (json, "baseUrl") != client->getBaseUrl())
        return;

    const auto token = text (json, "token");
    if (token.isEmpty())
        return;

    client->setToken (token);
    const auto stored = json["user"];
    user = { text (stored, "id"), text (stored, "email"), text (stored, "name") };
    login = Login::loggedIn;
}

void HubSession::writeCredentials() const
{
    const auto file = dataDirectory.getChildFile (credentialsFileName);
    file.getParentDirectory().createDirectory();

    auto* stored = new juce::DynamicObject();
    stored->setProperty ("id", user.id);
    stored->setProperty ("email", user.email);
    stored->setProperty ("name", user.name);

    auto* root = new juce::DynamicObject();
    root->setProperty ("baseUrl", client->getBaseUrl());
    root->setProperty ("token", client->getToken());
    root->setProperty ("user", juce::var (stored));

    const auto credentials = juce::JSON::toString (juce::var (root));
    juce::TemporaryFile temporary (file);
   #if JUCE_MAC || JUCE_LINUX
    const int descriptor = ::open (temporary.getFile().getFullPathName().toRawUTF8(),
                                   O_WRONLY | O_CREAT | O_EXCL, S_IRUSR | S_IWUSR);
    if (descriptor < 0)
        return;
    ::close (descriptor);
   #endif
    if (temporary.getFile().appendText (credentials))
        temporary.overwriteTargetFileWithTemporary();
}

void HubSession::beginLogin()
{
    if (login != Login::loggedOut)
        return;

    login = Login::waitingForApproval;
    lastError.clear();
    deviceLogin = {};
    pollInFlight = false;
    const int generation = ++loginGeneration;
    sendChangeMessage();

    run ([this, client = client, name = clientName, generation]
    {
        DeviceLogin result;
        const auto outcome = client->startDeviceLogin (name, result);
        later ([this, outcome, result, generation]
        {
            if (generation != loginGeneration || login != Login::waitingForApproval)
                return;

            if (outcome.failed())
            {
                login = Login::loggedOut;
                lastError = outcome.getErrorMessage();
            }
            else
            {
                deviceLogin = result;
                startTimer (result.pollIntervalSeconds * 1000);
            }
            sendChangeMessage();
        });
    });
}

void HubSession::timerCallback()
{
    if (pollInFlight || login != Login::waitingForApproval)
        return;

    pollInFlight = true;
    run ([this, client = client, deviceCode = deviceLogin.deviceCode, generation = loginGeneration]
    {
        juce::String token, error;
        HubUser newUser;
        const auto outcome = client->pollDeviceLogin (deviceCode, token, newUser, error);
        later ([this, outcome, token, newUser, error, generation]
        {
            if (generation != loginGeneration)
                return;
            pollInFlight = false;
            if (login != Login::waitingForApproval)
                return;

            switch (outcome)
            {
                case HubClient::Poll::pending:
                    break;
                case HubClient::Poll::approved:
                    stopTimer();
                    finishLogin (token, newUser);
                    break;
                case HubClient::Poll::expired:
                    stopTimer();
                    login = Login::loggedOut;
                    lastError = "Der Code ist abgelaufen. Bitte neu verbinden.";
                    sendChangeMessage();
                    break;
                case HubClient::Poll::failed:
                    lastError = error;
                    sendChangeMessage();
                    break;
            }
        });
    });
}

void HubSession::cancelLogin()
{
    if (login != Login::waitingForApproval)
        return;

    stopTimer();
    ++loginGeneration;
    login = Login::loggedOut;
    deviceLogin = {};
    sendChangeMessage();
}

void HubSession::finishLogin (const juce::String& token, const HubUser& newUser)
{
    client->setToken (token);
    user = newUser;
    login = Login::loggedIn;
    lastError.clear();
    deviceLogin = {};
    writeCredentials();
    sendChangeMessage();
    refreshProjects();
}

void HubSession::logout()
{
    if (login == Login::loggedIn)
        run ([client = client, token = client->getToken()] { client->logout (token); });

    forgetSession ({});
}

void HubSession::forgetSession (const juce::String& message)
{
    stopTimer();
    ++loginGeneration;
    client->setToken ({});
    dataDirectory.getChildFile (credentialsFileName).deleteFile();

    login = Login::loggedOut;
    user = {};
    deviceLogin = {};
    projects.clear();
    tracks.clear();
    versions.clear();
    for (int slot = 1; slot <= numVersionSlots; ++slot)
        clearSlot (slot);
    cancelUpload (message.isNotEmpty() ? message : juce::String ("Abgemeldet"));

    lastError = message;
    sendChangeMessage();
}

bool HubSession::failed (const juce::Result& result)
{
    if (result.wasOk())
        return false;

    if (result.getErrorMessage() == HubClient::unauthorized)
        forgetSession (sessionExpiredMessage);
    else
    {
        lastError = result.getErrorMessage();
        sendChangeMessage();
    }
    return true;
}

// Browsing

void HubSession::refreshProjects()
{
    if (login != Login::loggedIn)
        return;

    run ([this, client = client, generation = loginGeneration]
    {
        std::vector<HubProject> result;
        const auto outcome = client->fetchProjects (result);
        later ([this, outcome, result, generation]
        {
            if (generation != loginGeneration || failed (outcome))
                return;

            projects = result;
            lastError.clear();
            const bool known = std::any_of (projects.begin(), projects.end(), [this] (const auto& p) { return p.id == projectId; });
            if (! known)
            {
                projectId.clear();
                trackId.clear();
                tracks.clear();
                versions.clear();
            }
            sendChangeMessage();
            if (known)
                fetchTracks();
        });
    });
}

void HubSession::selectProject (const juce::String& id)
{
    if (id == projectId)
        return;

    projectId = id;
    trackId.clear();
    tracks.clear();
    versions.clear();
    for (int slot = 1; slot <= numVersionSlots; ++slot)
        clearSlot (slot);
    sendChangeMessage();

    if (projectId.isNotEmpty())
        fetchTracks();
}

void HubSession::fetchTracks()
{
    run ([this, client = client, id = projectId, generation = loginGeneration]
    {
        std::vector<HubTrack> result;
        const auto outcome = client->fetchTracks (id, result);
        later ([this, outcome, result, id, generation]
        {
            if (generation != loginGeneration || id != projectId || failed (outcome))
                return;

            tracks = result;
            const bool known = std::any_of (tracks.begin(), tracks.end(), [this] (const auto& t) { return t.id == trackId; });
            if (! known)
            {
                trackId.clear();
                versions.clear();
            }
            sendChangeMessage();
            if (known)
                fetchVersions();
        });
    });
}

void HubSession::selectTrack (const juce::String& id)
{
    if (id == trackId)
        return;

    trackId = id;
    versions.clear();
    for (int slot = 1; slot <= numVersionSlots; ++slot)
        clearSlot (slot);
    sendChangeMessage();

    if (trackId.isNotEmpty())
        fetchVersions();
}

void HubSession::fetchVersions()
{
    run ([this, client = client, id = trackId, generation = loginGeneration]
    {
        std::vector<HubVersion> result;
        const auto outcome = client->fetchVersions (id, result);
        later ([this, outcome, result, id, generation]
        {
            if (generation != loginGeneration || id != trackId || failed (outcome))
                return;

            versions = result;
            sendChangeMessage();
            applyPendingSlots();
        });
    });
}

void HubSession::applyPendingSlots()
{
    for (int slot = 1; slot <= numVersionSlots; ++slot)
    {
        auto& w = work[(size_t) (slot - 1)];
        if (w.pendingVersionId.isNotEmpty())
            assignVersion (slot, std::exchange (w.pendingVersionId, {}));
    }
}

// Slots

juce::File HubSession::cacheFileFor (const HubVersion& version) const
{
    const auto name = juce::File::createLegalFileName (version.originalFileName);
    if (version.id.isEmpty() || version.id.length() > 64
        || ! version.id.containsOnly ("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-")
        || name.isEmpty() || name == "." || name == "..")
        return {};

    const auto root = dataDirectory.getChildFile ("cache");
    const auto file = root.getChildFile (version.id).getChildFile (name);
    return file.isAChildOf (root) ? file : juce::File();
}

void HubSession::dropSlotAudio (int slotIndex)
{
    if (onSlotAudio != nullptr)
        onSlotAudio (slotIndex, nullptr);
}

void HubSession::assignVersion (int slotIndex, const juce::String& versionId)
{
    if (versionId.isEmpty())
    {
        clearSlot (slotIndex);
        return;
    }

    auto& slot = slots[(size_t) (slotIndex - 1)];
    auto& w = work[(size_t) (slotIndex - 1)];
    if (slot.versionId == versionId && slot.status != SlotStatus::failed && slot.status != SlotStatus::pending)
        return;

    clearSlot (slotIndex);
    const auto found = std::find_if (versions.begin(), versions.end(), [&] (const auto& v) { return v.id == versionId; });
    if (found == versions.end())
    {
        // The version list isn't there yet (restored session); pick it up when it arrives
        w.pendingVersionId = versionId;
        slot.versionId = versionId;
        slot.status = SlotStatus::pending;
        return;
    }
    const HubVersion version = *found;

    w.file = cacheFileFor (version);
    w.knownLufs = version.integratedLufs;

    slot.versionId = version.id;
    slot.name = version.displayName();
    slot.status = SlotStatus::downloading;

    if (w.file == juce::File())
    {
        slot.status = SlotStatus::failed;
        slot.error = juce::String::fromUTF8 ("Ung\xC3\xBCltiger Cache-Pfad");
        return;
    }

    if (w.file.existsAsFile())
    {
        decodeSlot (slotIndex);
        return;
    }

    run ([this, client = client, version, file = w.file, generation = w.generation, slotIndex, cancelled = w.cancelled]
    {
        juce::String url;
        auto outcome = client->fetchDownloadUrl (version.id, url);
        if (outcome.wasOk())
        {
            int lastPercent = -1;
            outcome = client->downloadFile (url, file, [this, slotIndex, generation, &lastPercent] (double progress)
            {
                const int percent = (int) (progress * 100.0);
                if (percent == lastPercent)
                    return;
                lastPercent = percent;
                later ([this, slotIndex, generation, progress]
                {
                    if (work[(size_t) (slotIndex - 1)].generation != generation)
                        return;
                    slots[(size_t) (slotIndex - 1)].progress = progress;
                    sendChangeMessage();
                });
            }, *cancelled);
        }

        later ([this, outcome, slotIndex, generation]
        {
            if (work[(size_t) (slotIndex - 1)].generation != generation)
                return;

            if (outcome.wasOk())
            {
                decodeSlot (slotIndex);
                return;
            }
            if (outcome.getErrorMessage() == HubClient::unauthorized)
            {
                forgetSession (sessionExpiredMessage);
                return;
            }
            auto& slot = slots[(size_t) (slotIndex - 1)];
            slot.status = SlotStatus::failed;
            slot.error = outcome.getErrorMessage();
            sendChangeMessage();
        });
    });
}

void HubSession::decodeSlot (int slotIndex)
{
    auto& slot = slots[(size_t) (slotIndex - 1)];
    auto& w = work[(size_t) (slotIndex - 1)];

    slot.status = SlotStatus::decoding;
    slot.progress = 1.0;
    sendChangeMessage();

    const double rate = hostSampleRate.load();
    if (rate <= 0)
        return;   // decoded once the host has told us its sample rate

    const int generation = ++w.generation;
    run ([this, file = w.file, knownLufs = w.knownLufs, rate, generation, slotIndex]
    {
        juce::String error;
        auto audio = decodeFile (formats, file, rate, knownLufs, error);
        later ([this, audio, error, generation, slotIndex]
        {
            if (work[(size_t) (slotIndex - 1)].generation != generation)
                return;

            auto& slot = slots[(size_t) (slotIndex - 1)];
            if (audio == nullptr)
            {
                slot.status = SlotStatus::failed;
                slot.error = error;
            }
            else
            {
                slot.status = SlotStatus::ready;
                slot.integratedLufs = audio->integratedLufs;
                if (onSlotAudio != nullptr)
                    onSlotAudio (slotIndex, audio);
            }
            sendChangeMessage();
        });
    });
}

void HubSession::clearSlot (int slotIndex)
{
    auto& w = work[(size_t) (slotIndex - 1)];
    w.cancelled->store (true);
    w.cancelled = std::make_shared<std::atomic<bool>> (false);
    ++w.generation;
    w.file = juce::File();
    w.knownLufs.reset();
    w.pendingVersionId.clear();

    slots[(size_t) (slotIndex - 1)] = {};
    dropSlotAudio (slotIndex);
    sendChangeMessage();
}

void HubSession::setHostSampleRate (double sampleRate)
{
    if (std::abs (hostSampleRate.load() - sampleRate) < 0.5)
        return;

    hostSampleRate.store (sampleRate);
    for (int slot = 1; slot <= numVersionSlots; ++slot)
    {
        const auto status = slots[(size_t) (slot - 1)].status;
        if ((status == SlotStatus::ready || status == SlotStatus::decoding) && work[(size_t) (slot - 1)].file.existsAsFile())
        {
            dropSlotAudio (slot);
            decodeSlot (slot);
        }
    }
}

// Uploading a recorded bounce

void HubSession::setBounceArmed (bool armed)
{
    if (capture.usesSyncFolder() || isUploadPending() || armed == capture.isArmed()
        || (armed && (login != Login::loggedIn || trackId.isEmpty())))
        return;

    upload = {};
    if (armed)
    {
        upload.trackId = trackId;
        upload.trackName = trackId;
        for (const auto& track : tracks)
            if (track.id == trackId)
                upload.trackName = track.name;
    }
    capture.setArmed (armed);
}

void HubSession::pollBounce()
{
    capture.finishIfIdle (juce::Time::getMillisecondCounter());
    const auto recording = capture.takeFinished();
    if (! recording)
        return;

    if (recording->error.isNotEmpty())
    {
        upload.error = recording->error;
        return;
    }

    upload.file = recording->file;
    upload.seconds = recording->seconds;
    upload.label = std::exchange (bounceLabel, {});
    Capture::cleanUp (capture.getDirectory());
    startUpload();
}

void HubSession::retryUpload()
{
    if (upload.status == UploadStatus::failed && ! capture.usesSyncFolder())
        startUpload();
}

void HubSession::discardUpload()
{
    if (upload.status == UploadStatus::none)
        return;

    cancelUpload ({});
    if (upload.status != UploadStatus::done)
        capture.discardFile();
    upload = {};
    sendChangeMessage();
}

void HubSession::cancelUpload (const juce::String& reason)
{
    if (upload.status != UploadStatus::uploading)
        return;

    uploadCancelled->store (true);
    uploadCancelled = std::make_shared<std::atomic<bool>> (false);
    ++uploadGeneration;
    upload.status = UploadStatus::failed;
    upload.error = reason;
    sendChangeMessage();
}

void HubSession::startUpload()
{
    upload.progress = 0;
    upload.error.clear();
    upload.status = UploadStatus::failed;
    if (capture.usesSyncFolder())
        upload.error = "Aufnahme wartet auf manuellen Upload.";
    else if (login != Login::loggedIn)
        upload.error = "Nicht mit Music Hub verbunden";
    else
        upload.status = UploadStatus::uploading;
    sendChangeMessage();

    if (upload.status != UploadStatus::uploading)
        return;

    const int generation = ++uploadGeneration;
    run ([this, client = client, file = upload.file, track = upload.trackId, label = upload.label,
          cancelled = uploadCancelled, generation]
    {
        constexpr auto mimeType = "audio/flac";
        constexpr juce::int64 maxSize = (juce::int64) 500 * 1024 * 1024;
        const auto size = file.getSize();
        int versionNumber = 0;

        auto outcome = juce::Result::ok();
        if (size <= 0)
            outcome = juce::Result::fail ("Aufnahme nicht gefunden");
        else if (size > maxSize)
            outcome = juce::Result::fail (juce::String::fromUTF8 ("Aufnahme ist gr\xC3\xB6\xC3\x9F" "er als 500 MB"));

        HubClient::UploadTarget target;
        if (outcome.wasOk())
            outcome = client->requestUploadUrl (track, file.getFileName(), mimeType, size, target);

        if (outcome.wasOk())
        {
            int lastPercent = -1;
            outcome = client->putFile (target.uploadUrl, file, mimeType, [this, generation, &lastPercent] (double progress)
            {
                const int percent = (int) (progress * 100.0);
                if (percent == lastPercent)
                    return;
                lastPercent = percent;
                later ([this, generation, progress]
                {
                    if (generation != uploadGeneration)
                        return;
                    upload.progress = progress;
                    sendChangeMessage();
                });
            }, *cancelled);
        }

        if (outcome.wasOk() && cancelled->load())
            outcome = juce::Result::fail ("Abgebrochen");
        if (outcome.wasOk())
            outcome = client->createVersion (track, target.fileKey, label, juce::SHA256 (file).toHexString(),
                                             file.getFileName(), mimeType, size, versionNumber);

        later ([this, outcome, versionNumber, generation]
        {
            if (generation != uploadGeneration)
                return;

            if (outcome.getErrorMessage() == HubClient::unauthorized)
            {
                forgetSession (sessionExpiredMessage);
                return;
            }

            if (outcome.failed())
            {
                upload.status = UploadStatus::failed;
                upload.error = outcome.getErrorMessage();
            }
            else
            {
                upload.status = UploadStatus::done;
                upload.progress = 1.0;
                upload.versionNumber = versionNumber;
                capture.discardFile();
                if (upload.trackId == trackId && projectId.isNotEmpty())
                    fetchTracks();   // new version count, then the version list
            }
            sendChangeMessage();
        });
    });
}

// State saved with the DAW session

juce::ValueTree HubSession::toState() const
{
    juce::ValueTree state ("hub");
    state.setProperty ("syncFolder", capture.usesSyncFolder(), nullptr);
    state.setProperty ("project", projectId, nullptr);
    state.setProperty ("track", trackId, nullptr);
    for (int slot = 1; slot <= numVersionSlots; ++slot)
    {
        const auto& current = slots[(size_t) (slot - 1)];
        const auto& w = work[(size_t) (slot - 1)];
        state.setProperty ("slot" + juce::String (slot),
                           current.versionId.isNotEmpty() ? current.versionId : w.pendingVersionId, nullptr);
    }
    return state;
}

void HubSession::restoreState (const juce::ValueTree& state)
{
    // A host can start rendering before the message thread restores the comparison slots.
    capture.setSyncFolder (state.getProperty ("syncFolder", false));
    if (state.hasType ("hub"))
        later ([this, state] { restoreSelection (state); });
}

void HubSession::restoreSelection (const juce::ValueTree& state)
{
    projectId = state.getProperty ("project").toString();
    trackId = state.getProperty ("track").toString();
    for (int slot = 1; slot <= numVersionSlots; ++slot)
    {
        clearSlot (slot);
        work[(size_t) (slot - 1)].pendingVersionId = state.getProperty ("slot" + juce::String (slot)).toString();
    }
    sendChangeMessage();
    refreshProjects();
}
