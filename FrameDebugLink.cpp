#include "FrameDebugLink.h"

// The game's end in a development build, and the editor's: any other game
// compiles nothing from here.
#if (defined(DEKI_DEVELOPMENT) && !defined(DEKI_EDITOR)) || defined(DEKI_EDITOR)

#include "DekiRenderSystem.h"
#include "DevTweaks.h"
#include "GpuCounters.h"
#include "PixelFormat.h"
#ifdef DEKI_CAPABILITY_OPENGL
#include "GLPresenter.h"
#endif

#include <deki/Engine.h>
#include <deki/LogSystem.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <algorithm>
#include <chrono>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#define DEKI_LINK_SOCKETS 1
#elif defined(__unix__) || defined(__APPLE__)
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#define DEKI_LINK_SOCKETS 1
#endif

namespace DekiRendering
{
namespace FrameDebugLink
{

#ifdef DEKI_LINK_SOCKETS
namespace
{

#ifdef _WIN32
using Socket = SOCKET;
const Socket kNoSocket = INVALID_SOCKET;
void CloseSocket(Socket s)
{
    closesocket(s);
}
bool WouldBlock()
{
    return WSAGetLastError() == WSAEWOULDBLOCK;
}
void NoWaiting(Socket s)
{
    u_long on = 1;
    ioctlsocket(s, FIONBIO, &on);
}
bool StartSockets()
{
    static const bool s_Started = []
    {
        WSADATA data;
        return WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    return s_Started;
}
#else
using Socket = int;
const Socket kNoSocket = -1;
void CloseSocket(Socket s)
{
    close(s);
}
bool WouldBlock()
{
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}
void NoWaiting(Socket s)
{
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
}
bool StartSockets()
{
    return true;
}
#endif

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;  // a closed connection is an error, not a signal
#else
constexpr int kSendFlags = 0;
#endif

// The longest message taken: a frame of a large screen's steps.
constexpr uint32_t kLongestMessage = 512u * 1024u * 1024u;

/// Sends all of `size` bytes, waiting while the connection is full. False
/// when it is gone.
bool SendAll(Socket s, const uint8_t* data, size_t size)
{
    while (size > 0)
    {
        const int chunk = static_cast<int>(std::min<size_t>(size, 1u << 20));
        const int sent = send(s, reinterpret_cast<const char*>(data), chunk, kSendFlags);
        if (sent > 0)
        {
            data += sent;
            size -= static_cast<size_t>(sent);
            continue;
        }
        if (sent < 0 && WouldBlock())
        {
#ifdef _WIN32
            fd_set out;
            FD_ZERO(&out);
            FD_SET(s, &out);
            timeval wait{ 1, 0 };
            select(0, nullptr, &out, nullptr, &wait);
#else
            pollfd p{ s, POLLOUT, 0 };
            poll(&p, 1, 1000);
#endif
            continue;
        }
        return false;
    }
    return true;
}

bool SendLinkMessage(Socket s, uint8_t kind, const uint8_t* payload = nullptr, size_t size = 0)
{
    uint8_t head[5];
    const uint32_t length = static_cast<uint32_t>(size + 1);
    std::memcpy(head, &length, 4);
    head[4] = kind;
    return SendAll(s, head, sizeof(head)) && (size == 0 || SendAll(s, payload, size));
}

/// Reads what has come into `in`, without waiting. False when the
/// connection is gone.
bool Receive(Socket s, std::vector<uint8_t>& in)
{
    uint8_t chunk[64 * 1024];
    for (;;)
    {
        const int got = recv(s, reinterpret_cast<char*>(chunk), sizeof(chunk), 0);
        if (got > 0)
        {
            in.insert(in.end(), chunk, chunk + got);
            continue;
        }
        return got < 0 && WouldBlock();
    }
}

/// The next whole message in `in`, taken out of it: its kind and payload.
/// False while none is whole yet; `bad` when the bytes are not messages.
bool NextMessage(std::vector<uint8_t>& in, uint8_t& kind, std::vector<uint8_t>& payload, bool& bad)
{
    bad = false;
    if (in.size() < 4)
    {
        return false;
    }
    uint32_t length = 0;
    std::memcpy(&length, in.data(), 4);
    if (length == 0 || length > kLongestMessage)
    {
        bad = true;
        return false;
    }
    if (in.size() < 4u + length)
    {
        return false;
    }
    kind = in[4];
    payload.assign(in.begin() + 5, in.begin() + 4 + length);
    in.erase(in.begin(), in.begin() + 4 + length);
    return true;
}

}  // namespace
#endif  // DEKI_LINK_SOCKETS

// ---------------------------------------------------------------------------
// The game's end.
// ---------------------------------------------------------------------------

#if defined(DEKI_DEVELOPMENT) && !defined(DEKI_EDITOR)

#ifdef DEKI_LINK_SOCKETS
namespace
{

Socket s_Listen = kNoSocket;
Socket s_Editor = kNoSocket;
std::vector<uint8_t> s_In;
bool s_SaidPaused = false;

// "timing <seconds>": the frames measured, a pass of the main loop each,
// until `s_TimingEnds`.
using Clock = std::chrono::steady_clock;
bool s_Timing = false;
Clock::time_point s_TimingEnds;
Clock::time_point s_LastPass;
std::vector<float> s_FrameMs;
double s_UpdateMs = 0.0, s_RenderMs = 0.0, s_PresentMs = 0.0;

// The GPU's own counters over the same frames, where a package reads them
// (GpuCounters.h); else why not.
GpuCounterSource* s_Counting = nullptr;
std::string s_CountersMissing;

// "screenshot": the next frame shown is sent while this is set. Without a GL
// presenter, the engine's frame buffer, given this many passes to have one.
bool s_PictureWanted = false;
int s_PicturePasses = 0;
constexpr int kPicturePasses = 30;

void Reply(const std::string& text);

void DropEditor()
{
    if (s_Editor != kNoSocket)
    {
        CloseSocket(s_Editor);
        s_Editor = kNoSocket;
        DEKI_LOG_INFO("Frame Debugger: the editor went");
    }
    s_In.clear();
}

void SendState()
{
    const uint8_t paused = Deki::Engine::GetInstance().IsPaused() ? 1 : 0;
    s_SaidPaused = paused != 0;
    if (!SendLinkMessage(s_Editor, kState, &paused, 1))
    {
        DropEditor();
    }
}

void StartCounters()
{
    s_Counting = nullptr;
    s_CountersMissing.clear();
    for (GpuCounterSource* source : GpuCounterSources())
    {
        std::string error;
        if (source->Start(error))
        {
            s_Counting = source;
            return;
        }
        s_CountersMissing += (s_CountersMissing.empty() ? "" : "; ") + error;
    }
    if (s_CountersMissing.empty())
    {
        s_CountersMissing = "no package here reads this GPU's counters";
    }
}

/// Writes JSON text without its quotes going wrong.
std::string Quoted(const std::string& text)
{
    std::string out = "\"";
    for (char c : text)
    {
        if (c == '"' || c == '\\')
        {
            out += '\\';
        }
        out += static_cast<unsigned char>(c) < 0x20 ? ' ' : c;
    }
    return out + "\"";
}

/// The counters over the frames timed, as a JSON field: "gpu" with each a
/// frame, or "gpuMissing" with why there are none.
std::string TakeCounters(uint32_t frames)
{
    if (!s_Counting)
    {
        return ",\"gpuMissing\":" + Quoted(s_CountersMissing);
    }
    const Deki::Engine& engine = Deki::Engine::GetInstance();
    const uint32_t pixels = static_cast<uint32_t>(engine.GetScreenWidth()) * engine.GetScreenHeight();
    std::string gpu;
    std::vector<GpuCounter> counters;
    const bool taken = s_Counting->Take(frames, pixels, gpu, counters);
    s_Counting->Stop();
    s_Counting = nullptr;
    if (!taken)
    {
        return ",\"gpuMissing\":\"the GPU's counters gave nothing\"";
    }
    std::string out = ",\"gpu\":{\"name\":" + Quoted(gpu) + ",\"perFrame\":[";
    for (size_t i = 0; i < counters.size(); ++i)
    {
        char value[64];
        std::snprintf(value, sizeof(value), "%.6g", counters[i].value);
        out += (i ? ",{" : "{") + std::string("\"name\":") + Quoted(counters[i].name) + ",\"value\":" + value +
               ",\"unit\":" + Quoted(counters[i].unit) + "}";
    }
    return out + "]}";
}

/// Counts this pass of the main loop as a frame while timing, and sends what
/// was measured when the time is up.
void TimeFrames()
{
    if (!s_Timing)
    {
        return;
    }
    const Clock::time_point now = Clock::now();
    if (s_LastPass.time_since_epoch().count() != 0)
    {
        s_FrameMs.push_back(std::chrono::duration<float, std::milli>(now - s_LastPass).count());
        const Deki::Engine::FrameTimings t = Deki::Engine::GetInstance().GetLastFrameTimings();
        s_UpdateMs += t.update;
        s_RenderMs += t.render;
        s_PresentMs += t.present;
    }
    s_LastPass = now;
    if (now < s_TimingEnds)
    {
        return;
    }
    s_Timing = false;
    std::vector<float> sorted = s_FrameMs;
    std::sort(sorted.begin(), sorted.end());
    const size_t n = sorted.size();
    double sum = 0.0;
    for (float ms : sorted)
    {
        sum += ms;
    }
    const auto at = [&](double share) { return n ? sorted[std::min(n - 1, static_cast<size_t>(share * n))] : 0.0f; };
    char text[512];
    std::snprintf(text, sizeof(text),
                  "{\"frames\":%u,\"frameMs\":%.2f,\"fps\":%.1f,\"medianMs\":%.2f,\"p95Ms\":%.2f,"
                  "\"longestMs\":%.2f,\"updateMs\":%.2f,\"renderMs\":%.2f,\"presentMs\":%.2f}",
                  static_cast<unsigned>(n), n ? sum / n : 0.0, n && sum > 0.0 ? 1000.0 * n / sum : 0.0, at(0.5),
                  at(0.95), n ? sorted.back() : 0.0f, n ? s_UpdateMs / n : 0.0, n ? s_RenderMs / n : 0.0,
                  n ? s_PresentMs / n : 0.0);
    std::string reply = text;
    reply.insert(reply.size() - 1, TakeCounters(static_cast<uint32_t>(n)));
    Reply(reply);
}

template <Deki::ColorFormat F>
void ToRgb(const uint8_t* pixels, size_t count, std::vector<uint8_t>& rgb)
{
    for (size_t i = 0; i < count; ++i)
    {
        uint8_t a = 255;
        DekiPixel::ReadDstPixel<F>(pixels, i, rgb[i * 3], rgb[i * 3 + 1], rgb[i * 3 + 2], a);
    }
}

/// The frame a screenshot asked for, once there is one: the GL presenter's
/// as shown, else the engine's frame buffer. False while it is not there.
bool TakePicture(std::vector<uint8_t>& rgb, int& width, int& height)
{
#ifdef DEKI_CAPABILITY_OPENGL
    if (DekiGL::GLPresenter* presenter = DekiGL::GLPresenter::Active())
    {
        return presenter->TakeShown(rgb, width, height);
    }
#endif
    const Deki::Engine& engine = Deki::Engine::GetInstance();
    const uint8_t* frame = engine.GetFrameBuffer();
    if (!frame)
    {
        return false;
    }
    width = engine.GetScreenWidth();
    height = engine.GetScreenHeight();
    const size_t count = static_cast<size_t>(width) * height;
    rgb.assign(count * 3, 0);
    switch (engine.GetFrameBufferFormat())
    {
        case Deki::ColorFormat::RGB565: ToRgb<Deki::ColorFormat::RGB565>(frame, count, rgb); break;
        case Deki::ColorFormat::RGB888: ToRgb<Deki::ColorFormat::RGB888>(frame, count, rgb); break;
        case Deki::ColorFormat::ARGB8888: ToRgb<Deki::ColorFormat::ARGB8888>(frame, count, rgb); break;
        case Deki::ColorFormat::RGB565A8: ToRgb<Deki::ColorFormat::RGB565A8>(frame, count, rgb); break;
    }
    return true;
}

/// Sends the screenshot asked for once it is there.
void SendPicture()
{
    if (!s_PictureWanted)
    {
        return;
    }
    std::vector<uint8_t> rgb;
    int width = 0, height = 0;
    if (!TakePicture(rgb, width, height))
    {
        if (--s_PicturePasses <= 0)
        {
            s_PictureWanted = false;
            Reply("failed: no frame to take a screenshot of");
        }
        return;
    }
    s_PictureWanted = false;
    std::vector<uint8_t> bytes(8);
    const uint32_t size[2] = { static_cast<uint32_t>(width), static_cast<uint32_t>(height) };
    std::memcpy(bytes.data(), size, 8);
    bytes.insert(bytes.end(), rgb.begin(), rgb.end());
    DEKI_LOG_INFO("Frame Debugger: sending a screenshot, %dx%d", width, height);
    if (!SendLinkMessage(s_Editor, kPicture, bytes.data(), bytes.size()))
    {
        DropEditor();
    }
}

void Command(const std::string& line)
{
    if (line == "screenshot")
    {
        s_PictureWanted = true;
        s_PicturePasses = kPicturePasses;
#ifdef DEKI_CAPABILITY_OPENGL
        if (DekiGL::GLPresenter* presenter = DekiGL::GLPresenter::Active())
        {
            presenter->RequestShown();
            return;
        }
#endif
        DekiRenderSystem::RequestFrameCapture();
        return;
    }
    double seconds = 0.0;
    if (std::sscanf(line.c_str(), "timing %lf", &seconds) == 1)
    {
        s_Timing = true;
        s_FrameMs.clear();
        s_UpdateMs = s_RenderMs = s_PresentMs = 0.0;
        s_LastPass = Clock::time_point{};
        if (s_Counting)
        {
            s_Counting->Stop();
        }
        StartCounters();
        s_TimingEnds = Clock::now() + std::chrono::milliseconds(static_cast<long long>(seconds * 1000.0));
        return;
    }
    std::string said;
    const DevTweaks::Result result = DevTweaks::Apply(line, said);
    DEKI_LOG_INFO("Frame Debugger: %s", said.c_str());
    Reply(std::string(result == DevTweaks::Result::Done ? "ok: " : "failed: ") + said);
}

void Poll()
{
    TimeFrames();
    if (s_Editor == kNoSocket)
    {
        const Socket editor = accept(s_Listen, nullptr, nullptr);
        if (editor == kNoSocket)
        {
            return;
        }
        s_Editor = editor;
        NoWaiting(s_Editor);
        int on = 1;
        setsockopt(s_Editor, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof(on));
        DEKI_LOG_INFO("Frame Debugger: the editor is connected");
        SendState();
        if (s_Editor == kNoSocket)
        {
            return;
        }
    }
    if (!Receive(s_Editor, s_In))
    {
        DropEditor();
        return;
    }
    uint8_t kind = 0;
    std::vector<uint8_t> payload;
    bool bad = false;
    while (NextMessage(s_In, kind, payload, bad))
    {
        if (kind == kTake)
        {
            FrameDebug::Request();
        }
        else if (kind == kContinue)
        {
            FrameDebug::Continue();
        }
        else if (kind == kHello)
        {
            SendState();
        }
        else if (kind == kCommand)
        {
            Command(std::string(payload.begin(), payload.end()));
        }
    }
    if (bad)
    {
        DropEditor();
        return;
    }
    // A frame taken goes to the editor, as it is.
    FrameDebug::Capture capture;
    if (FrameDebug::TakeCapture(capture))
    {
        std::vector<uint8_t> bytes;
        FrameDebug::Pack(capture, bytes);
        DEKI_LOG_INFO("Frame Debugger: sending a frame of %u steps, %u KB", static_cast<unsigned>(capture.steps.size()),
                      static_cast<unsigned>(bytes.size() / 1024));
        if (!SendLinkMessage(s_Editor, kFrame, bytes.data(), bytes.size()))
        {
            DropEditor();
            return;
        }
    }
    SendPicture();
    if (s_Editor == kNoSocket)
    {
        return;
    }
    if (Deki::Engine::GetInstance().IsPaused() != s_SaidPaused)
    {
        SendState();
    }
}

void Reply(const std::string& text)
{
    if (s_Editor != kNoSocket &&
        !SendLinkMessage(s_Editor, kReply, reinterpret_cast<const uint8_t*>(text.data()), text.size()))
    {
        DropEditor();
    }
}

}  // namespace

void StartServer()
{
    if (s_Listen != kNoSocket || !StartSockets())
    {
        return;
    }
    const Socket listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener == kNoSocket)
    {
        DEKI_LOG_WARNING("Frame Debugger: no socket to listen on");
        return;
    }
    int on = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&on), sizeof(on));
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_port = htons(kPort);
    // The loopback address only: the editor comes through an SSH tunnel.
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(listener, reinterpret_cast<const sockaddr*>(&at), sizeof(at)) != 0 || listen(listener, 1) != 0)
    {
        DEKI_LOG_WARNING("Frame Debugger: cannot listen on port %u", static_cast<unsigned>(kPort));
        CloseSocket(listener);
        return;
    }
    NoWaiting(listener);
    s_Listen = listener;
    Deki::Engine::GetInstance().RegisterLoopPoll(&Poll);
    DEKI_LOG_INFO("Frame Debugger: a development build; the editor can take its frames (port %u, this device only)",
                  static_cast<unsigned>(kPort));
}

#else

void StartServer()
{
    DEKI_LOG_INFO("Frame Debugger: no sockets here; the editor takes the frames over the serial port, where the "
                  "platform answers DEKI:FRAME (the ESP32 HAL does)");
}

#endif  // DEKI_LINK_SOCKETS

#endif  // DEKI_DEVELOPMENT && !DEKI_EDITOR

// ---------------------------------------------------------------------------
// The editor's end.
// ---------------------------------------------------------------------------

#if defined(DEKI_EDITOR) && defined(DEKI_LINK_SOCKETS)

Client::~Client()
{
    Close();
}

bool Client::Connect(uint16_t port)
{
    if (Connected())
    {
        return true;
    }
    if (!StartSockets())
    {
        return false;
    }
    const Socket s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == kNoSocket)
    {
        return false;
    }
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_port = htons(port);
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, reinterpret_cast<const sockaddr*>(&at), sizeof(at)) != 0)
    {
        CloseSocket(s);
        return false;
    }
    NoWaiting(s);
    int on = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof(on));
    m_Socket = static_cast<Client::Socket>(s);
    m_In.clear();
    m_Paused = false;
    return Send(kHello);
}

void Client::Close()
{
    if (m_Socket != kNone)
    {
        CloseSocket(static_cast<Socket>(m_Socket));
        m_Socket = kNone;
    }
    m_In.clear();
}

bool Client::Send(uint8_t kind)
{
    if (!Connected())
    {
        return false;
    }
    if (!SendLinkMessage(static_cast<Socket>(m_Socket), kind))
    {
        Close();
        return false;
    }
    return true;
}

bool Client::SendCommand(const std::string& line)
{
    if (!Connected())
    {
        return false;
    }
    if (!SendLinkMessage(static_cast<Socket>(m_Socket), kCommand, reinterpret_cast<const uint8_t*>(line.data()),
                         line.size()))
    {
        Close();
        return false;
    }
    return true;
}

bool Client::TakeReply(std::string& out)
{
    if (m_Replies.empty())
    {
        return false;
    }
    out = m_Replies.front();
    m_Replies.erase(m_Replies.begin());
    return true;
}

bool Client::Poll()
{
    if (!Connected())
    {
        return false;
    }
    if (!Receive(static_cast<Socket>(m_Socket), m_In))
    {
        Close();
        return false;
    }
    uint8_t kind = 0;
    std::vector<uint8_t> payload;
    bool bad = false;
    while (NextMessage(m_In, kind, payload, bad))
    {
        if (kind == kState && !payload.empty())
        {
            m_Paused = payload[0] != 0;
        }
        else if (kind == kReply)
        {
            m_Replies.emplace_back(payload.begin(), payload.end());
        }
        else if (kind == kPicture)
        {
            m_Picture = std::move(payload);
            m_HasPicture = m_Picture.size() >= 8;
            payload = {};
        }
        else if (kind == kFrame)
        {
            m_HasCapture = FrameDebug::Unpack(payload.data(), payload.size(), m_Capture);
            if (!m_HasCapture)
            {
                DEKI_LOG_WARNING("Frame Debugger: the device's frame did not read");
            }
        }
    }
    if (bad)
    {
        Close();
        return false;
    }
    return true;
}

bool Client::TakeCapture(FrameDebug::Capture& out)
{
    if (!m_HasCapture)
    {
        return false;
    }
    out = std::move(m_Capture);
    m_Capture = FrameDebug::Capture{};
    m_HasCapture = false;
    return true;
}

bool Client::TakePicture(std::vector<uint8_t>& rgb, int& width, int& height)
{
    if (!m_HasPicture)
    {
        return false;
    }
    m_HasPicture = false;
    uint32_t size[2] = {};
    std::memcpy(size, m_Picture.data(), 8);
    if (static_cast<uint64_t>(size[0]) * size[1] * 3 != m_Picture.size() - 8)
    {
        DEKI_LOG_WARNING("Frame Debugger: the device's screenshot did not read");
        return false;
    }
    width = static_cast<int>(size[0]);
    height = static_cast<int>(size[1]);
    rgb.assign(m_Picture.begin() + 8, m_Picture.end());
    m_Picture.clear();
    return true;
}

size_t Client::Receiving(size_t& total) const
{
    total = 0;
    if (m_In.size() < 4)
    {
        return 0;
    }
    uint32_t length = 0;
    std::memcpy(&length, m_In.data(), 4);
    total = 4u + length;
    return m_In.size();
}

#elif defined(DEKI_EDITOR)

Client::~Client() = default;
bool Client::Connect(uint16_t)
{
    return false;
}
void Client::Close()
{
}
bool Client::Send(uint8_t)
{
    return false;
}
bool Client::SendCommand(const std::string&)
{
    return false;
}
bool Client::TakeReply(std::string&)
{
    return false;
}
bool Client::Poll()
{
    return false;
}
bool Client::TakeCapture(FrameDebug::Capture&)
{
    return false;
}
bool Client::TakePicture(std::vector<uint8_t>&, int&, int&)
{
    return false;
}
size_t Client::Receiving(size_t& total) const
{
    total = 0;
    return 0;
}

#endif

}  // namespace FrameDebugLink
}  // namespace DekiRendering

#endif
