#include <winsock2.h>
#include <ws2tcpip.h>
#include <Windows.h>
#include <IUtilHTTPClient.h>
#include <curl/curl.h>

#include <array>
#include <cctype>
#include <chrono>
#include <exception>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
namespace fs = std::filesystem;

static void Require(bool condition, std::string_view message)
{
    if (!condition)
        throw std::runtime_error(std::string(message));
}

template <class Expected, class Actual>
static void Equal(const Expected& expected, const Actual& actual, std::string_view message)
{
    Require(expected == actual, message);
}

class Winsock
{
public:
    Winsock()
    {
        WSADATA data{};
        Require(WSAStartup(MAKEWORD(2, 2), &data) == 0, "WSAStartup failed");
    }
    ~Winsock() { WSACleanup(); }
};

class Socket
{
public:
    explicit Socket(SOCKET value = INVALID_SOCKET) : value(value) {}
    ~Socket()
    {
        if (value != INVALID_SOCKET) closesocket(value);
    }
    Socket(const Socket&)            = delete;
    Socket& operator=(const Socket&) = delete;
    SOCKET  value;
};

static unsigned short BindLoopback(Socket& socket)
{
    Require(socket.value != INVALID_SOCKET, "socket failed");
    sockaddr_in address{};
    address.sin_family      = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    Require(bind(socket.value, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0, "bind failed");
    int length = sizeof(address);
    Require(getsockname(socket.value, reinterpret_cast<sockaddr*>(&address), &length) == 0, "getsockname failed");
    return ntohs(address.sin_port);
}

class HttpServer
{
public:
    explicit HttpServer(int requestCount = 1) : listener(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP))
    {
        port = BindLoopback(listener);
        Require(listen(listener.value, SOMAXCONN) == 0, "listen failed");
        worker = std::thread([this, requestCount] {
            try
            {
                for (int i = 0; i < requestCount; ++i)
                {
                    Socket connection(accept(listener.value, nullptr, nullptr));
                    Require(connection.value != INVALID_SOCKET, "accept failed");
                    constexpr DWORD receiveTimeoutMs = 3000;
                    setsockopt(connection.value, SOL_SOCKET, SO_RCVTIMEO,
                               reinterpret_cast<const char*>(&receiveTimeoutMs), sizeof(receiveTimeoutMs));
                    setsockopt(connection.value, SOL_SOCKET, SO_SNDTIMEO,
                               reinterpret_cast<const char*>(&receiveTimeoutMs), sizeof(receiveTimeoutMs));
                    Respond(connection.value);
                }
            }
            catch (...)
            {
                error = std::current_exception();
            }
        });
    }

    ~HttpServer()
    {
        // Closing our listener also unblocks accept when a test fails early.
        closesocket(listener.value);
        if (worker.joinable()) worker.join();
        listener.value = INVALID_SOCKET;
    }

    std::string Url(std::string_view path) const
    {
        return "http://127.0.0.1:" + std::to_string(port) + std::string(path);
    }

    void Finish()
    {
        if (worker.joinable()) worker.join();
        if (error) std::rethrow_exception(error);
    }

    std::string lastRequest;

    // The body of /slow, sent one byte at a time
    static constexpr std::string_view slowBody         = "hello world";
    static constexpr auto             slowByteInterval = 200ms;

private:
    static void SendAll(SOCKET connection, std::string_view bytes)
    {
        while (!bytes.empty())
        {
            int sent = send(connection, bytes.data(), static_cast<int>(bytes.size()), 0);
            Require(sent > 0, "send failed");
            bytes.remove_prefix(sent);
        }
    }

    void Respond(SOCKET connection)
    {
        std::array<char, 4096> buffer{};
        std::string            request;
        size_t                 headerEnd      = std::string::npos;
        size_t                 bodySize       = 0;
        constexpr size_t       maxRequestSize = 64 * 1024;
        while (headerEnd == std::string::npos || request.size() < headerEnd + 4 + bodySize)
        {
            int received = recv(connection, buffer.data(), static_cast<int>(buffer.size()), 0);
            Require(received > 0, "recv failed");
            request.append(buffer.data(), received);
            Require(request.size() <= maxRequestSize, "test request too large");
            headerEnd = request.find("\r\n\r\n");
            if (headerEnd != std::string::npos)
            {
                const auto lengthPosition = request.find("\r\nContent-Length:");
                if (lengthPosition < headerEnd)
                    bodySize = std::stoul(request.substr(lengthPosition + std::string_view("\r\nContent-Length:").size()));
            }
        }
        lastRequest = request;
        if (request.starts_with("GET /redirect "))
        {
            SendAll(connection, "HTTP/1.1 302 Found\r\nLocation: /final\r\nX-Intermediate: stale\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        }
        else if (request.starts_with("GET /final "))
        {
            SendAll(connection, "HTTP/1.1 103 Early Hints\r\nX-Interim: stale\r\n\r\n");
            SendAll(connection, "HTTP/1.1 200 OK\r\nX-Port-Test: present\r\nX-Repeated: first\r\nX-Repeated: second\r\nContent-Length: 11\r\nConnection: close\r\n\r\nhello world");
        }
        else if (request.starts_with("GET /stream "))
        {
            SendAll(connection, "HTTP/1.1 200 OK\r\nX-Port-Test: present\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n");
            SendAll(connection, "5\r\nhello\r\n");
            std::this_thread::sleep_for(10ms);
            SendAll(connection, "6\r\n world\r\n0\r\n\r\n");
        }
        else if (request.starts_with("GET /slow "))
        {
            SendAll(connection, "HTTP/1.1 200 OK\r\nX-Port-Test: present\r\nContent-Length: " + std::to_string(slowBody.size()) + "\r\nConnection: close\r\n\r\n");
            for (const char& byte : slowBody)
            {
                std::this_thread::sleep_for(slowByteInterval);
                SendAll(connection, std::string_view(&byte, 1));
            }
        }
        else if (request.starts_with("GET /stall "))
        {
            SendAll(connection, "HTTP/1.1 200 OK\r\nX-Port-Test: present\r\nContent-Length: 11\r\nConnection: close\r\n\r\nhello");
            // Keep the connection open: only the client may end the transfer, before the receive timeout expires.
            Equal(0, recv(connection, buffer.data(), static_cast<int>(buffer.size()), 0), "client must close a stalled transfer");
        }
        else
        {
            const bool        missing = request.starts_with("GET /missing ");
            const std::string body    = (request.starts_with("POST /echo ") || request.starts_with("PUT /echo ")) ? request.substr(headerEnd + 4, bodySize) : (missing ? "missing" : "hello world");
            const std::string status  = missing ? "404 Not Found" : "200 OK";
            SendAll(connection, "HTTP/1.1 " + status + "\r\nX-Port-Test: present\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
        }
    }

    Socket             listener;
    unsigned short     port{};
    std::thread        worker;
    std::exception_ptr error;
};

class Module
{
public:
    Module(const fs::path& dllPath, const fs::path& curlPath, bool installed)
    {
        if (!installed)
        {
            curl = LoadLibraryW(curlPath.c_str());
            Require(curl != nullptr, "cannot load built libcurl");
            ownCurl = true;
        }
        dll = LoadLibraryW(dllPath.c_str());
        if (!dll)
        {
            const auto error = GetLastError();
            if (ownCurl) FreeLibrary(curl);
            throw std::runtime_error("cannot load client DLL; Windows error " + std::to_string(error));
        }
        if (installed)
        {
            curl = GetModuleHandleW(curlPath.filename().c_str());
            Require(curl != nullptr, "installed client did not load its libcurl");
            std::array<wchar_t, 32768> loadedPath{};
            Require(GetModuleFileNameW(curl, loadedPath.data(), static_cast<DWORD>(loadedPath.size())) != 0,
                    "cannot locate loaded libcurl");
            Require(fs::equivalent(curlPath, loadedPath.data()), "client loaded libcurl from outside the install root");
        }
        factory = reinterpret_cast<CreateInterfaceFn>(GetProcAddress(dll, CREATEINTERFACE_PROCNAME));
        Require(factory != nullptr, "missing CreateInterface export");
    }
    ~Module()
    {
        if (dll) FreeLibrary(dll);
        if (ownCurl && curl) FreeLibrary(curl);
    }
    Module(const Module&)            = delete;
    Module& operator=(const Module&) = delete;

    IUtilHTTPClientFactory* GetFactory() const
    {
        int  result = IFACE_FAILED;
        auto value  = static_cast<IUtilHTTPClientFactory*>(factory(UTIL_HTTPCLIENT_FACTORY_LIBCURL_INTERFACE_VERSION, &result));
        Require(value != nullptr, "missing _008 factory interface");
        Equal(IFACE_OK, result, "factory return code");
        return value;
    }

    HMODULE           curl{};
    CreateInterfaceFn factory{};

private:
    HMODULE dll{};
    bool    ownCurl{};
};

class Client
{
public:
    explicit Client(Module& module)
    {
        value = module.GetFactory()->CreateUtilHTTPClient();
        Require(value != nullptr, "client creation failed");
        CUtilHTTPClientCreationContext context;
        value->Init(&context);
    }
    ~Client()
    {
        value->Shutdown();
        value->Destroy();
    }
    IUtilHTTPClient* value{};
};

struct Results
{
    int                               completions{};
    int                               destroyed{};
    int                               status{};
    bool                              completed{};
    bool                              error{};
    std::string                       errorMessage;
    std::string                       body;
    std::string                       streamed;
    std::string                       header;
    bool                              streamHeaderPresent{true};
    std::vector<UtilHTTPRequestState> states;
};

class Callbacks : public IUtilHTTPCallbacks
{
public:
    explicit Callbacks(Results& results) : results(results) {}
    void Destroy() override
    {
        ++results.destroyed;
        delete this;
    }
    void OnResponseComplete(IUtilHTTPRequest*, IUtilHTTPResponse* response) override
    {
        ++results.completions;
        results.status       = response->GetStatusCode();
        results.completed    = response->IsResponseCompleted();
        results.error        = response->IsResponseError();
        results.errorMessage = response->GetResponseErrorMessage();
        auto payload         = response->GetPayload();
        results.body.assign(payload->GetBytes(), payload->GetLength());
        if (const auto header = response->GetHeaderValue("x-port-test")) results.header = header;
    }
    void OnUpdateState(IUtilHTTPRequest*, IUtilHTTPResponse*, UtilHTTPRequestState state) override
    {
        results.states.push_back(state);
    }
    void OnReceiveData(IUtilHTTPRequest*, IUtilHTTPResponse* response, const void* bytes, size_t size) override
    {
        results.streamed.append(static_cast<const char*>(bytes), size);
        const auto header = response->GetHeaderValue("X-Port-Test");
        results.streamHeaderPresent &= header && std::string_view(header) == "present";
    }

private:
    Results& results;
};

struct DestroyRequest
{
    void operator()(IUtilHTTPRequest* value) const
    {
        if (value) value->Destroy();
    }
};
using Request = std::unique_ptr<IUtilHTTPRequest, DestroyRequest>;

static void Pump(IUtilHTTPClient* client, const Results& results)
{
    const auto deadline = std::chrono::steady_clock::now() + 8s;
    while (!results.completions && std::chrono::steady_clock::now() < deadline)
    {
        client->RunFrame();
        std::this_thread::sleep_for(1ms);
    }
    Equal(1, results.completions, "expected one completion within deadline");
}

static void SuccessfulResponse(const Results& results)
{
    Equal(200, results.status, "HTTP status");
    Require(results.completed && !results.error, "response should complete successfully");
    Equal(std::string("present"), results.header, "response header");
    Equal(std::vector{UtilHTTPRequestState::Requesting, UtilHTTPRequestState::Responding, UtilHTTPRequestState::Finished},
          results.states, "request state callbacks");
}

static void FactoryTest(Module& module)
{
    int result = IFACE_OK;
    Require(module.factory("unknown-interface", &result) == nullptr, "unknown interface should fail");
    Equal(IFACE_FAILED, result, "unknown interface return code");
    auto direct = static_cast<IUtilHTTPClient*>(module.factory(UTIL_HTTPCLIENT_LIBCURL_INTERFACE_VERSION, &result));
    Require(direct != nullptr, "missing _008 client interface");
    Equal(IFACE_OK, result, "client interface return code");
    CUtilHTTPClientCreationContext context;
    direct->Init(&context);
    direct->Shutdown();
    direct->Destroy();
    Client client(module);
    Require(client.value->GetRequestById(UTILHTTP_REQUEST_INVALID_ID) == nullptr, "new pool must be empty");
}

static void UrlTest(Module& module)
{
    auto factory = module.GetFactory();
    auto parsed  = factory->ParseUrl("https://example.test/resource?q=1");
    Require(parsed != nullptr, "valid URL rejected");
    Equal(std::string_view("example.test"), std::string_view(parsed->GetHost()), "URL host");
    Equal(443, parsed->GetPort(), "default HTTPS port");
    Equal(std::string_view("/resource?q=1"), std::string_view(parsed->GetTarget()), "URL target");
    Require(parsed->IsSecure(), "default HTTPS must be secure");
    parsed->Destroy();
    Require(factory->ParseUrl("ftp://example.test/file") == nullptr, "unsupported URL accepted");
    Require(factory->ParseUrl("http://example.test:65536/file") == nullptr, "invalid port accepted");
}

static void SyncTest(Module& module, bool post, bool missing)
{
    HttpServer server;
    Results    results;
    Client     client(module);
    const auto url = server.Url(post ? "/echo" : (missing ? "/missing" : "/get"));
    Request    request(client.value->CreateSyncRequest(url.c_str(), post ? UtilHTTPMethod::Post : UtilHTTPMethod::Get,
                                                       new Callbacks(results)));
    Require(request != nullptr, "sync request creation failed");
    Require(!request->WaitForCompleteTimeout(0), "unsent request must not be complete");
    constexpr std::string_view posted = "port=standalone&value=123";
    if (post)
    {
        request->SetPostBody("application/x-www-form-urlencoded", posted.data(), posted.size());
        request->SetField("X-Request-Test", "custom");
    }
    request->SetTimeout(2);
    request->Send();
    Pump(client.value, results);
    Require(request->WaitForCompleteTimeout(0) && request->IsFinished(), "sync request must finish after pumping");
    if (missing)
    {
        Equal(404, results.status, "HTTP error status");
        Require(results.completed && results.error && !request->IsRequestSuccessful(), "HTTP error must be reported");
        Require(!results.errorMessage.empty(), "HTTP error message missing");
    }
    else
    {
        SuccessfulResponse(results);
        Equal(std::string(post ? posted : "hello world"), results.body, "response body");
        auto   response = request->GetResponse();
        size_t size{};
        Require(response->GetHeaderSize("X-PORT-TEST", &size), "header size lookup failed");
        Equal(size_t{8}, size, "header size including terminator");
        std::vector<char> header(size);
        Require(response->GetHeader("X-Port-Test", header.data(), header.size()), "header copy failed");
        Equal(std::string("present"), std::string(header.data()), "header copy value");
        Require(response->GetHeaderValue("absent") == nullptr, "missing header must return null");
    }
    server.Finish();
    if (post)
        Require(server.lastRequest.find("X-Request-Test: custom\r\n") != std::string::npos, "custom request header not sent");
    request.reset();
    Equal(1, results.destroyed, "sync callback ownership");
}

static void HeaderBufferTest(Module& module)
{
    HttpServer server;
    Results    results;
    Client     client(module);
    Request    request(client.value->CreateSyncRequest(server.Url("/get").c_str(), UtilHTTPMethod::Get, new Callbacks(results)));
    Require(request != nullptr, "header request creation failed");
    request->SetTimeout(2);
    request->Send();
    Pump(client.value, results);
    server.Finish();
    auto                response = request->GetResponse();
    std::array<char, 3> guarded{'A', 'B', 'C'};
    Require(!response->GetHeader("X-Port-Test", &guarded[1], 0), "zero-size buffer must be rejected");
    Equal(std::array<char, 3>{'A', 'B', 'C'}, guarded, "zero-size lookup must not write any bytes");
    Require(!response->GetHeader("X-Port-Test", nullptr, 0), "null zero-size buffer must be rejected");
    Require(!response->GetHeader("X-Port-Test", nullptr, 8), "null buffer must be rejected");
    Require(!response->GetHeader(nullptr, &guarded[1], 1), "null header name must be rejected");
    Require(response->GetHeader("X-Port-Test", &guarded[1], 1), "one-byte buffer should be terminated");
    Equal(std::array<char, 3>{'A', '\0', 'C'}, guarded, "one-byte lookup must preserve surrounding bytes");
    std::array<char, 4> truncated{};
    Require(response->GetHeader("X-Port-Test", truncated.data(), truncated.size()), "truncated header lookup");
    Equal(std::string_view("pre"), std::string_view(truncated.data()), "truncated header must be terminated");
    Require(!response->GetHeader("absent", &guarded[1], 1), "missing header must fail");
}

static void PutTest(Module& module)
{
    Client client(module);
    // Include an embedded NUL and a replacement body to check the copied size and ownership.
    const std::string body("put\0body", 8);
    for (const auto& payload : {body, std::string{}})
    {
        HttpServer server;
        Results    results;
        Request    request(client.value->CreateSyncRequest(server.Url("/echo").c_str(), UtilHTTPMethod::Put, new Callbacks(results)));
        Require(request != nullptr, "PUT request creation failed");
        request->SetPostBody(nullptr, "old", 3);
        auto copiedBody = payload;
        request->SetPostBody("application/octet-stream", copiedBody.data(), copiedBody.size());
        copiedBody.assign("changed after SetPostBody");
        request->SetTimeout(2);
        request->Send();
        Pump(client.value, results);
        server.Finish();
        SuccessfulResponse(results);
        Require(server.lastRequest.starts_with("PUT /echo HTTP/1.1\r\n"), "PUT must retain its method after setting a body");
        Equal(payload, results.body, "PUT method and exact body must reach the echo endpoint");
    }
}

class RedirectCallbacks : public Callbacks
{
public:
    explicit RedirectCallbacks(Results& results) : Callbacks(results) {}
    void OnResponseComplete(IUtilHTTPRequest* request, IUtilHTTPResponse* response) override
    {
        CheckHeaders(response);
        Callbacks::OnResponseComplete(request, response);
    }
    void OnReceiveData(IUtilHTTPRequest* request, IUtilHTTPResponse* response, const void* bytes, size_t size) override
    {
        CheckHeaders(response);
        Callbacks::OnReceiveData(request, response, bytes, size);
    }
    bool headersValid{true};

private:
    void CheckHeaders(IUtilHTTPResponse* response)
    {
        const auto length   = response->GetHeaderValue("Content-Length");
        const auto repeated = response->GetHeaderValue("X-Repeated");
        headersValid &= length && std::string_view(length) == "11" && repeated && std::string_view(repeated) == "first\r\nsecond" && !response->GetHeaderValue("Location") && !response->GetHeaderValue("X-Intermediate") && !response->GetHeaderValue("X-Interim");
    }
};

static void RedirectTest(Module& module, bool stream)
{
    HttpServer server(2);
    Results    results;
    Client     client(module);
    auto       callbacks = new RedirectCallbacks(results);
    const auto url       = server.Url("/redirect");
    Request    request(stream ? client.value->CreateAsyncStreamRequest(url.c_str(), UtilHTTPMethod::Get, callbacks) : client.value->CreateSyncRequest(url.c_str(), UtilHTTPMethod::Get, callbacks));
    Require(request != nullptr, "redirect request creation failed");
    request->SetFollowLocation(true);
    request->SetTimeout(2);
    request->Send();
    Pump(client.value, results);
    server.Finish();
    SuccessfulResponse(results);
    Require(callbacks->headersValid, "only final response headers should be visible, including during streaming");
    Equal(std::string("hello world"), stream ? results.streamed : results.body, "redirect body");
    if (stream) Require(results.streamHeaderPresent, "stream headers must be ready before data");
}

static void AsyncTest(Module& module, bool stream)
{
    HttpServer server(stream ? 1 : 2);
    Results    results;
    Results    retainedResults;
    Client     client(module);
    const auto url     = server.Url(stream ? "/stream" : "/get");
    auto       request = stream ? client.value->CreateAsyncStreamRequest(url.c_str(), UtilHTTPMethod::Get, new Callbacks(results)) : client.value->CreateAsyncRequest(url.c_str(), UtilHTTPMethod::Get, new Callbacks(results));
    Require(request != nullptr, "async request creation failed");
    Require(request->IsAsync() && request->IsStream() == stream, "request type");
    client.value->AddToRequestPool(request);
    const auto id = request->GetRequestId();
    Require(id != UTILHTTP_REQUEST_INVALID_ID, "pool must assign a request ID");
    Equal(request, client.value->GetRequestById(id), "pool lookup");
    request->SetTimeout(2);
    request->Send();
    Pump(client.value, results);
    SuccessfulResponse(results);
    Require(client.value->GetRequestById(id) == nullptr, "auto-destroyed request must leave pool");
    Equal(1, results.destroyed, "async callback must be destroyed exactly once");
    if (stream)
    {
        Equal(std::string("hello world"), results.streamed, "streamed body");
        Require(results.streamHeaderPresent, "headers must be available during stream callbacks");
        Equal(std::string{}, results.body, "stream should not buffer response body");
    }
    else
    {
        Equal(std::string("hello world"), results.body, "async body");
        auto retained = client.value->CreateAsyncRequest(url.c_str(), UtilHTTPMethod::Get, new Callbacks(retainedResults));
        Require(retained != nullptr, "retained request creation failed");
        retained->SetAutoDestroyOnFinish(false);
        client.value->AddToRequestPool(retained);
        const auto retainedId = retained->GetRequestId();
        retained->SetTimeout(2);
        retained->Send();
        Pump(client.value, retainedResults);
        SuccessfulResponse(retainedResults);
        Require(client.value->GetRequestById(retainedId) != nullptr, "retained request must stay in pool");
        Require(client.value->DestroyRequestById(retainedId), "manual pool destruction failed");
        Require(!client.value->DestroyRequestById(retainedId), "destroyed ID must not be found");
        Equal(1, retainedResults.destroyed, "retained callback ownership");
    }
    server.Finish();
}

static size_t CountRequestHeader(std::string_view request, std::string_view fieldName)
{
    const size_t headerEnd = request.find("\r\n\r\n");
    if (headerEnd == std::string_view::npos)
        return 0;

    std::string lowerTarget;
    lowerTarget.reserve(fieldName.size());
    for (char c : fieldName)
        lowerTarget.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));

    size_t count = 0;
    size_t pos   = request.find("\r\n");
    while (pos != std::string_view::npos && pos < headerEnd)
    {
        const size_t lineStart = pos + 2;
        const size_t lineEnd   = request.find("\r\n", lineStart);
        if (lineEnd == std::string_view::npos || lineStart >= headerEnd)
            break;

        const std::string_view line  = request.substr(lineStart, lineEnd - lineStart);
        const size_t           colon = line.find(':');
        if (colon != std::string_view::npos)
        {
            std::string lowerLineName;
            lowerLineName.reserve(colon);
            for (char c : line.substr(0, colon))
                lowerLineName.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));

            if (lowerLineName == lowerTarget)
                ++count;
        }
        pos = lineEnd;
    }
    return count;
}

static void RequestHeadersTest(Module& module)
{
    Client client(module);

    // Default request should include exactly one default User-Agent header.
    {
        HttpServer server;
        Results    results;
        Request    request(client.value->CreateSyncRequest(server.Url("/get").c_str(), UtilHTTPMethod::Get, new Callbacks(results)));
        Require(request != nullptr, "default header request creation failed");
        request->SetTimeout(2);
        request->Send();
        Pump(client.value, results);
        server.Finish();
        SuccessfulResponse(results);
        Equal(size_t{1}, CountRequestHeader(server.lastRequest, "User-Agent"), "default request must send one User-Agent");
        Require(server.lastRequest.find("User-Agent: Mozilla/5.0") != std::string::npos, "default User-Agent missing");
    }

    // Overriding User-Agent, Host, and custom headers must replace existing values case-insensitively.
    {
        HttpServer server;
        Results    results;
        Request    request(client.value->CreateSyncRequest(server.Url("/get").c_str(), UtilHTTPMethod::Get, new Callbacks(results)));
        Require(request != nullptr, "override header request creation failed");
        request->SetField("User-Agent", "Half-Life");
        request->SetField("Cache-Control", "max-age=60");
        request->SetField("cache-control", "no-cache");
        request->SetField("X-Custom", "first");
        request->SetField("x-custom", "second");
        request->SetField("Host", "override.test");
        request->SetField(nullptr, "ignored");
        request->SetField("", "ignored");
        request->SetTimeout(2);
        request->Send();
        Pump(client.value, results);
        server.Finish();
        SuccessfulResponse(results);
        Equal(size_t{1}, CountRequestHeader(server.lastRequest, "User-Agent"), "overridden User-Agent must not duplicate");
        Require(server.lastRequest.find("User-Agent: Half-Life\r\n") != std::string::npos, "overridden User-Agent value mismatch");
        Require(server.lastRequest.find("Mozilla/5.0") == std::string::npos, "default User-Agent must be replaced");
        Equal(size_t{1}, CountRequestHeader(server.lastRequest, "Cache-Control"), "overridden Cache-Control must not duplicate");
        Require(server.lastRequest.find("cache-control: no-cache\r\n") != std::string::npos, "overridden Cache-Control value mismatch");
        Require(server.lastRequest.find("max-age=60") == std::string::npos, "old Cache-Control value must be replaced");
        Equal(size_t{1}, CountRequestHeader(server.lastRequest, "X-Custom"), "overridden custom header must not duplicate");
        Require(server.lastRequest.find("x-custom: second\r\n") != std::string::npos, "overridden custom header value mismatch");
        Equal(size_t{1}, CountRequestHeader(server.lastRequest, "Host"), "overridden Host must not duplicate");
        Require(server.lastRequest.find("Host: override.test\r\n") != std::string::npos, "overridden Host value mismatch");
    }
}

static void ConcurrentStreamTest(Module& module)
{
    constexpr int                     RequestCount = 5;
    HttpServer                        server(RequestCount);
    Client                            client(module);
    std::array<Results, RequestCount> results{};

    for (int i = 0; i < RequestCount; ++i)
    {
        auto request = client.value->CreateAsyncStreamRequest(server.Url("/stream").c_str(), UtilHTTPMethod::Get, new Callbacks(results[i]));
        Require(request != nullptr, "concurrent stream request creation failed");
        request->SetField("User-Agent", "Half-Life");
        request->SetField("Cache-Control", "no-cache");
        client.value->AddToRequestPool(request);
        request->SetTimeout(5);
        request->Send();
    }

    const auto deadline = std::chrono::steady_clock::now() + 8s;
    while (std::chrono::steady_clock::now() < deadline)
    {
        client.value->RunFrame();
        int completed = 0;
        for (const auto& item : results)
            completed += item.completions;
        if (completed == RequestCount)
            break;
        std::this_thread::sleep_for(1ms);
    }

    server.Finish();
    for (const auto& item : results)
    {
        Equal(1, item.completions, "each concurrent stream request must complete once");
        SuccessfulResponse(item);
        Equal(std::string("hello world"), item.streamed, "concurrent streamed body");
        Require(item.streamHeaderPresent, "concurrent stream headers must be ready");
        Equal(1, item.destroyed, "concurrent stream callback must be destroyed once");
    }
}

static void LowSpeedTimeoutTest(Module& module)
{
    Client client(module);

    // A transfer that keeps receiving data may outlast the total limit that SetLowSpeedTimeout replaces.
    {
        constexpr int totalTimeoutSeconds = 1;
        constexpr int minBytesPerSecond   = 1;
        constexpr int stallSeconds        = 2;
        static_assert(HttpServer::slowByteInterval * HttpServer::slowBody.size() > std::chrono::seconds(totalTimeoutSeconds));

        HttpServer server;
        Results    results;
        Request    request(client.value->CreateAsyncStreamRequest(server.Url("/slow").c_str(), UtilHTTPMethod::Get, new Callbacks(results)));
        Require(request != nullptr, "slow request creation failed");
        request->SetTimeout(totalTimeoutSeconds);
        request->SetLowSpeedTimeout(minBytesPerSecond, stallSeconds);
        request->Send();
        Pump(client.value, results);
        server.Finish();
        SuccessfulResponse(results);
        Equal(HttpServer::slowBody, std::string_view(results.streamed), "slow streamed body");
    }

    // A transfer that stops receiving data must fail instead of hanging.
    {
        // Far above the few bytes that /stall sends, so the test does not wait for libcurl's speed average to decay
        constexpr int minBytesPerSecond = 1000;
        constexpr int stallSeconds      = 1;

        HttpServer server;
        Results    results;
        Request    request(client.value->CreateAsyncStreamRequest(server.Url("/stall").c_str(), UtilHTTPMethod::Get, new Callbacks(results)));
        Require(request != nullptr, "stalled request creation failed");
        request->SetLowSpeedTimeout(minBytesPerSecond, stallSeconds);
        request->Send();
        Pump(client.value, results);
        Require(results.completed && results.error && !request->IsRequestSuccessful(), "stalled transfer must be reported as an error");
        Equal(std::string("hello"), results.streamed, "data received before the stall");
        request.reset();
        server.Finish();
        Equal(1, results.destroyed, "stalled callback ownership");
    }
}

static void TransportErrorTest(Module& module)
{
    // Reserve a port without listening so connection refusal is deterministic.
    Socket     reserved(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    auto       port = BindLoopback(reserved);
    Results    results;
    Client     client(module);
    const auto url = "http://127.0.0.1:" + std::to_string(port) + "/refused";
    Request    request(client.value->CreateSyncRequest(url.c_str(), UtilHTTPMethod::Get, new Callbacks(results)));
    Require(request != nullptr, "error request creation failed");
    request->SetTimeout(2);
    request->Send();
    Pump(client.value, results);
    Require(results.completed && results.error && !request->IsRequestSuccessful(), "transport error must be reported");
    Require(!results.errorMessage.empty(), "transport error message missing");
    Require(request->WaitForCompleteTimeout(0), "sync error must signal completion");
    request.reset();
    Equal(1, results.destroyed, "transport error callback ownership");
}

static void TlsTest(Module& module)
{
    using VersionInfo = curl_version_info_data* (*)(CURLversion);
    auto versionInfo  = reinterpret_cast<VersionInfo>(GetProcAddress(module.curl, "curl_version_info"));
    Require(versionInfo != nullptr, "curl_version_info export missing");
    const auto info = versionInfo(CURLVERSION_NOW);
    Require(info != nullptr && (info->features & CURL_VERSION_SSL), "libcurl SSL feature missing");
    Require(info->ssl_version && std::string_view(info->ssl_version).find("Schannel") != std::string_view::npos,
            "libcurl must use Schannel");
    bool https = false;
    for (auto protocol = info->protocols; protocol && *protocol; ++protocol)
        https |= std::string_view(*protocol) == "https";
    Require(https, "libcurl HTTPS protocol missing");
}

int wmain(int argc, wchar_t** argv)
{
    try
    {
        Require(argc == 4, "usage: UtilHTTPClientTests <client.dll> <libcurl.dll> <scenario>");
        Require(SetEnvironmentVariableW(L"NO_PROXY", L"127.0.0.1") != 0, "cannot bypass proxies for loopback tests");
        Winsock            winsock;
        const std::wstring scenario = argv[3];
        Module             module(fs::absolute(argv[1]), fs::absolute(argv[2]), scenario == L"Installed");
        if (scenario == L"Factory") FactoryTest(module);
        else if (scenario == L"Url")
            UrlTest(module);
        else if (scenario == L"SyncGet")
            SyncTest(module, false, false);
        else if (scenario == L"Post")
            SyncTest(module, true, false);
        else if (scenario == L"HeaderBuffers")
            HeaderBufferTest(module);
        else if (scenario == L"RequestHeaders")
            RequestHeadersTest(module);
        else if (scenario == L"ConcurrentStream")
            ConcurrentStreamTest(module);
        else if (scenario == L"LowSpeedTimeout")
            LowSpeedTimeoutTest(module);
        else if (scenario == L"Put")
            PutTest(module);
        else if (scenario == L"Redirect")
            RedirectTest(module, false);
        else if (scenario == L"RedirectStream")
            RedirectTest(module, true);
        else if (scenario == L"AsyncPool")
            AsyncTest(module, false);
        else if (scenario == L"Stream")
            AsyncTest(module, true);
        else if (scenario == L"HttpError")
            SyncTest(module, false, true);
        else if (scenario == L"TransportError")
            TransportErrorTest(module);
        else if (scenario == L"TLS")
            TlsTest(module);
        else if (scenario == L"Installed")
        {
            FactoryTest(module);
            TlsTest(module);
            SyncTest(module, false, false);
        }
        else
            throw std::runtime_error("unknown scenario");
        std::wcout << scenario << L" passed\n";
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
