#include "HubClient.h"

namespace
{
juce::String str (const juce::var& object, const char* key)
{
    return object.getProperty (key, juce::var()).toString();
}

std::optional<double> number (const juce::var& object, const char* key)
{
    const auto value = object.getProperty (key, juce::var());
    if (value.isDouble() || value.isInt() || value.isInt64())
        return static_cast<double> (value);
    return std::nullopt;
}

juce::var objectWith (const char* key, const juce::String& value)
{
    auto* object = new juce::DynamicObject();
    object->setProperty (key, value);
    return juce::var (object);
}

HubUser parseUser (const juce::var& object)
{
    return { str (object, "id"), str (object, "email"), str (object, "name") };
}
} // namespace

juce::String HubVersion::displayName() const
{
    juce::String name = "V" + juce::String (versionNumber);
    if (label.isNotEmpty())
        name << " - " << label;
    if (branchLabel.isNotEmpty())
        name << " (" << branchLabel << ")";
    return name;
}

HubClient::HubClient (juce::String url) : baseUrl (std::move (url)) {}

void HubClient::setToken (juce::String newToken)
{
    const juce::ScopedLock lock (tokenLock);
    token = std::move (newToken);
}

juce::String HubClient::getToken() const
{
    const juce::ScopedLock lock (tokenLock);
    return token;
}

HubClient::Running::Running (HubClient& c, juce::WebInputStream& s) : client (c), stream (s)
{
    const juce::ScopedLock lock (client.runningLock);
    client.running.add (&stream);
    if (client.cancelledAll)
        stream.cancel();
}

HubClient::Running::~Running()
{
    const juce::ScopedLock lock (client.runningLock);
    client.running.removeFirstMatchingValue (&stream);
}

void HubClient::cancel()
{
    const juce::ScopedLock lock (runningLock);
    cancelledAll = true;
    for (auto* stream : running)
        stream->cancel();
}

HubClient::HttpResponse HubClient::request (const juce::String& method, const juce::String& path, const juce::var& body,
                                            std::optional<juce::String> bearer)
{
    HttpResponse response;

    juce::URL url (baseUrl + "/api/v1" + path);
    juce::String headers ("Accept: application/json\r\n");

    if (! body.isVoid())
    {
        url = url.withPOSTData (juce::JSON::toString (body, true));
        headers << "Content-Type: application/json\r\n";
    }

    if (const auto token = bearer.value_or (getToken()); token.isNotEmpty())
        headers << "Authorization: Bearer " << token << "\r\n";

    juce::WebInputStream stream (url, false);
    stream.withExtraHeaders (headers)
          .withCustomRequestCommand (method)
          .withConnectionTimeout (15000)
          .withNumRedirectsToFollow (0);
    const Running registered (*this, stream);

    const bool connected = stream.connect (nullptr);
    response.status = stream.getStatusCode();
    if (! connected || stream.isError())
    {
        response.error = "Keine Verbindung zu " + baseUrl;
        return response;
    }

    response.json = juce::JSON::parse (stream.readEntireStreamAsString());

    if (response.status >= 400)
    {
        response.error = str (response.json, "error");
        if (response.error.isEmpty())
            response.error = "HTTP " + juce::String (response.status);
    }

    return response;
}

juce::Result HubClient::check (const HttpResponse& response) const
{
    if (response.status == 401)
        return juce::Result::fail (unauthorized);
    if (response.status == 403 && response.error == "Forbidden")
        return juce::Result::fail ("Keine Berechtigung");
    if (response.error.isNotEmpty())   // a server text must not pass for the 401 marker
        return juce::Result::fail (response.error == unauthorized ? "HTTP " + juce::String (response.status) : response.error);
    if (response.status < 200 || response.status >= 300)
        return juce::Result::fail ("HTTP " + juce::String (response.status));
    return juce::Result::ok();
}

juce::Result HubClient::startDeviceLogin (const juce::String& clientName, DeviceLogin& out)
{
    const auto response = request ("POST", "/auth/device", objectWith ("client", clientName));
    if (const auto result = check (response); result.failed())
        return result;

    out.deviceCode = str (response.json, "deviceCode");
    out.userCode = str (response.json, "userCode");
    out.verificationUrl = str (response.json, "verificationUrl");
    const juce::URL verification (out.verificationUrl);
    const auto domain = verification.getDomain();
    const bool loopback = domain == "localhost" || domain == "127.0.0.1";
    const auto authority = out.verificationUrl.fromFirstOccurrenceOf ("://", false, false).initialSectionNotContaining ("/?#");
    const auto hubAuthority = baseUrl.fromFirstOccurrenceOf ("://", false, false).initialSectionNotContaining ("/?#");
    if (! authority.equalsIgnoreCase (hubAuthority)
        || ! (verification.getScheme() == "https" || (loopback && verification.getScheme() == "http")))
        return juce::Result::fail (juce::String::fromUTF8 ("Ung\xC3\xBCltige Best\xC3\xA4tigungs-URL"));

    out.pollIntervalSeconds = juce::jmax (1, static_cast<int> (response.json.getProperty ("pollIntervalSeconds", 5)));
    return juce::Result::ok();
}

HubClient::Poll HubClient::pollDeviceLogin (const juce::String& deviceCode, juce::String& tokenOut, HubUser& userOut, juce::String& errorOut)
{
    const auto response = request ("POST", "/auth/device/token", objectWith ("deviceCode", deviceCode));

    if (response.status == 202)
        return Poll::pending;

    if (response.status == 200)
    {
        tokenOut = str (response.json, "token");
        userOut = parseUser (response.json["user"]);
        return Poll::approved;
    }

    errorOut = response.error;
    return response.status == 400 ? Poll::expired : Poll::failed;
}

juce::Result HubClient::logout (const juce::String& token)
{
    return check (request ("POST", "/auth/logout", {}, token));
}

juce::Result HubClient::fetchProjects (std::vector<HubProject>& out)
{
    const auto response = request ("GET", "/projects");
    if (const auto result = check (response); result.failed())
        return result;

    out.clear();
    if (const auto* items = response.json["projects"].getArray())
        for (const auto& item : *items)
        {
            const auto project = item["project"];
            out.push_back ({ str (project, "id"), str (project, "name"), str (project, "artist") });
        }

    return juce::Result::ok();
}

juce::Result HubClient::fetchTracks (const juce::String& projectId, std::vector<HubTrack>& out)
{
    const auto response = request ("GET", "/tracks/project/" + juce::URL::addEscapeChars (projectId, true));
    if (const auto result = check (response); result.failed())
        return result;

    out.clear();
    if (const auto* items = response.json["tracks"].getArray())
        for (const auto& item : *items)
            out.push_back ({ str (item, "id"), str (item, "name"), static_cast<int> (item.getProperty ("versionCount", 0)) });

    return juce::Result::ok();
}

juce::Result HubClient::fetchVersions (const juce::String& trackId, std::vector<HubVersion>& out)
{
    const auto response = request ("GET", "/versions/track/" + juce::URL::addEscapeChars (trackId, true));
    if (const auto result = check (response); result.failed())
        return result;

    out.clear();
    if (const auto* items = response.json["versions"].getArray())
        for (const auto& item : *items)
        {
            HubVersion version;
            version.id = str (item, "id");
            version.label = str (item, "label");
            version.branchLabel = str (item, "branchLabel");
            version.originalFileName = str (item, "originalFileName");
            version.versionNumber = static_cast<int> (item.getProperty ("versionNumber", 0));
            version.integratedLufs = number (item, "integratedLufs");
            out.push_back (std::move (version));
        }

    return juce::Result::ok();
}

juce::Result HubClient::fetchDownloadUrl (const juce::String& versionId, juce::String& urlOut)
{
    const auto response = request ("GET", "/versions/" + juce::URL::addEscapeChars (versionId, true) + "/download-url");
    if (const auto result = check (response); result.failed())
        return result;

    urlOut = str (response.json, "url");
    return urlOut.isNotEmpty() ? juce::Result::ok() : juce::Result::fail ("Keine Download-URL erhalten");
}

juce::Result HubClient::downloadFile (const juce::String& urlString, const juce::File& destination,
                                      const std::function<void (double)>& onProgress,
                                      const std::atomic<bool>& cancelled)
{
    // Presigned S3 URLs must stay byte for byte as issued, so no re-encoding of the query
    juce::WebInputStream stream (juce::URL::createWithoutParsing (urlString), false);
    stream.withConnectionTimeout (20000);
    const Running registered (*this, stream);

    const bool connected = stream.connect (nullptr);
    const int status = stream.getStatusCode();
    if (! connected || stream.isError() || status >= 400)
        return juce::Result::fail ("Download fehlgeschlagen (HTTP " + juce::String (status) + ")");

    destination.getParentDirectory().createDirectory();
    const juce::TemporaryFile temporary (destination);
    const auto& partFile = temporary.getFile();

    bool aborted = false;
    bool incomplete = false;
    {
        juce::FileOutputStream out (partFile);
        if (! out.openedOk())
            return juce::Result::fail ("Cache-Datei kann nicht geschrieben werden");

        const auto total = stream.getTotalLength();
        constexpr int chunkSize = 1 << 16;
        juce::HeapBlock<char> chunk (chunkSize);
        juce::int64 done = 0;

        while (! stream.isExhausted())
        {
            if (cancelled.load())
            {
                aborted = true;
                break;
            }

            const auto n = stream.read (chunk, chunkSize);
            if (n <= 0)
            {
                incomplete = n < 0 || ! stream.isExhausted();
                break;
            }

            if (! out.write (chunk, static_cast<size_t> (n)))
            {
                incomplete = true;
                break;
            }
            done += n;

            if (total > 0 && onProgress != nullptr)
                onProgress (static_cast<double> (done) / static_cast<double> (total));
        }

        out.flush();
        incomplete = incomplete || (total >= 0 && done != total) || out.getStatus().failed();
        incomplete = incomplete || stream.isError();
    }

    if (aborted)
        return juce::Result::fail ("Abgebrochen");

    if (incomplete)
        return juce::Result::fail (juce::String::fromUTF8 ("Download unvollst\xC3\xA4ndig"));

    if (! temporary.overwriteTargetFileWithTemporary())
        return juce::Result::fail ("Cache-Datei kann nicht umbenannt werden");

    return juce::Result::ok();
}

juce::Result HubClient::requestUploadUrl (const juce::String& trackId, const juce::String& fileName, const juce::String& mimeType,
                                          juce::int64 fileSize, UploadTarget& out)
{
    auto* body = new juce::DynamicObject();
    body->setProperty ("fileName", fileName);
    body->setProperty ("mimeType", mimeType);
    body->setProperty ("fileSize", fileSize);

    const auto response = request ("POST", "/versions/track/" + juce::URL::addEscapeChars (trackId, true) + "/upload-url",
                                   juce::var (body));
    if (const auto result = check (response); result.failed())
        return result;

    out.uploadUrl = str (response.json, "uploadUrl");
    out.fileKey = str (response.json, "fileKey");
    return out.uploadUrl.isNotEmpty() && out.fileKey.isNotEmpty() ? juce::Result::ok()
                                                                   : juce::Result::fail ("Keine Upload-URL erhalten");
}

juce::Result HubClient::putFile (const juce::String& urlString, const juce::File& file, const juce::String& mimeType,
                                 const std::function<void (double)>& onProgress, const std::atomic<bool>& cancelled)
{
    // Presigned: the URL stays as issued, Content-Type is part of the signature,
    // and the bucket gets no bearer token
    auto url = juce::URL::createWithoutParsing (urlString);
    {
        juce::MemoryBlock data;   // the URL keeps its own copy
        if (! file.loadFileAsData (data))
            return juce::Result::fail ("Aufnahme kann nicht gelesen werden");
        url = url.withPOSTData (data);
    }

    struct Progress : juce::WebInputStream::Listener
    {
        Progress (const std::function<void (double)>& f, const std::atomic<bool>& c) : report (f), stop (c) {}

        bool postDataSendProgress (juce::WebInputStream&, int sent, int total) override
        {
            if (total > 0 && report != nullptr)
                report ((double) sent / (double) total);
            return ! stop.load();
        }

        const std::function<void (double)>& report;
        const std::atomic<bool>& stop;
    } progress (onProgress, cancelled);

    juce::WebInputStream stream (url, false);
    stream.withExtraHeaders ("Content-Type: " + mimeType + "\r\n")
          .withCustomRequestCommand ("PUT")
          .withConnectionTimeout (20000)
          .withNumRedirectsToFollow (0);
    const Running registered (*this, stream);

    const bool connected = stream.connect (&progress);
    if (cancelled.load())
        return juce::Result::fail ("Abgebrochen");

    const int status = stream.getStatusCode();
    if (! connected || stream.isError() || status < 200 || status >= 300)
        return juce::Result::fail ("Upload fehlgeschlagen (" + (status > 0 ? "HTTP " + juce::String (status) : juce::String ("keine Verbindung")) + ")");

    return juce::Result::ok();
}

juce::Result HubClient::createVersion (const juce::String& trackId, const juce::String& fileKey, const juce::String& label,
                                       const juce::String& sha256, const juce::String& fileName, const juce::String& mimeType,
                                       juce::int64 fileSize, int& versionNumberOut)
{
    auto* body = new juce::DynamicObject();
    body->setProperty ("fileKey", fileKey);
    if (label.isNotEmpty())
        body->setProperty ("label", label);
    body->setProperty ("sha256", sha256);
    body->setProperty ("originalFileName", fileName);
    body->setProperty ("mimeType", mimeType);
    body->setProperty ("fileSize", fileSize);

    const auto response = request ("POST", "/versions/track/" + juce::URL::addEscapeChars (trackId, true), juce::var (body));
    const auto result = check (response);
    if (response.status >= 400 && response.status < 500)
        return result;

    const auto number = response.json["version"].getProperty ("versionNumber", {});
    if (result.failed() || (! number.isInt() && ! number.isInt64())
        || (juce::int64) number <= 0 || (juce::int64) number > INT_MAX)
        return juce::Result::fail (juce::String::fromUTF8 ("Keine Best\xC3\xA4tigung. Bitte zuerst die Versionsliste pr\xC3\xBC" "fen.")
                                   + (result.failed() ? " " + result.getErrorMessage() : juce::String()));
    versionNumberOut = static_cast<int> (number);
    return juce::Result::ok();
}
