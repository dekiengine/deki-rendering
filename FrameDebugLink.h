#pragma once

// The Frame Debugger across a connection: the editor takes the frames of a
// game running on a device (FrameDebug.h).
//
// A development build (DEKI_DEVELOPMENT) listens on the device's own
// loopback address only, on kPort: nothing on the network reaches it. The
// editor gets there through an SSH tunnel to the device (ssh -L), which is
// how it already installs games there, so the link is as private as SSH.
//
// Messages are a 32-bit little-endian length (of what follows), a kind byte
// and its payload:
//   editor to game: kTake (take a frame), kContinue (go on), kHello,
//                   kCommand (a line of text: a DevTweaks change,
//                   "timing <seconds>" to measure the frames for that long,
//                   or "screenshot" for the next frame shown)
//   game to editor: kState (one byte: paused or not), kFrame (FrameDebug::Pack),
//                   kReply (a line of text: what a command did; for timing,
//                   a JSON object of the frames measured, with the GPU's own
//                   counters a frame where a package reads them,
//                   GpuCounters.h), kPicture (a
//                   screenshot: width and height, 32-bit little-endian each,
//                   then RGB8 rows, top first)
//
// The game polls the connection on every pass of its main loop
// (Deki::Engine::RegisterLoopPoll), so it answers while it is paused.

#include "DekiRenderingPackage.h"
#include "FrameDebug.h"

#include <cstdint>
#include <string>
#include <vector>

namespace DekiRendering
{
namespace FrameDebugLink
{

/// The port a development build listens on, on its loopback address.
constexpr uint16_t kPort = 47821;

constexpr uint8_t kTake = 'T';
constexpr uint8_t kContinue = 'C';
constexpr uint8_t kHello = 'H';
constexpr uint8_t kState = 'S';
constexpr uint8_t kFrame = 'F';
constexpr uint8_t kCommand = 'X';
constexpr uint8_t kReply = 'R';
constexpr uint8_t kPicture = 'P';

#if defined(DEKI_DEVELOPMENT) && !defined(DEKI_EDITOR)
/// Starts listening, and polling on every pass of the main loop. A system
/// without sockets here (a microcontroller) says so in the log once.
DEKI_RENDERING_API void StartServer();
#else
inline void StartServer()
{
}
#endif

#ifdef DEKI_EDITOR

/// The editor's end: a connection to a game's link on this computer's
/// `port` (the near end of an SSH tunnel). Not thread-safe: one thread
/// polls it.
class DEKI_RENDERING_API Client
{
public:
    Client() = default;
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    /// Tries to connect, without waiting long. True once connected.
    bool Connect(uint16_t port);
    void Close();
    bool Connected() const { return m_Socket != kNone; }

    /// Sends a message of `kind` with no payload. False when the connection
    /// is gone.
    bool Send(uint8_t kind);
    /// Sends a command line (kCommand).
    bool SendCommand(const std::string& line);

    /// Reads what has come without waiting. False when the connection is
    /// gone.
    bool Poll();

    /// The last frame that came, once; false until one has.
    bool TakeCapture(FrameDebug::Capture& out);
    /// The oldest reply to a command that has come, once; false while none.
    bool TakeReply(std::string& out);
    /// The oldest screenshot that has come, once (RGB8, top row first);
    /// false while none.
    bool TakePicture(std::vector<uint8_t>& rgb, int& width, int& height);
    /// Whether the game said it is paused.
    bool Paused() const { return m_Paused; }
    /// Bytes of the message coming in so far, and how many it has: a frame
    /// takes a while over Wi-Fi. 0 of 0 between messages.
    size_t Receiving(size_t& total) const;

private:
#ifdef _WIN32
    using Socket = uintptr_t;
#else
    using Socket = int;
#endif
    static constexpr Socket kNone = static_cast<Socket>(-1);

    Socket m_Socket = kNone;
    std::vector<uint8_t> m_In;
    bool m_Paused = false;
    bool m_HasCapture = false;
    FrameDebug::Capture m_Capture;
    std::vector<std::string> m_Replies;
    std::vector<uint8_t> m_Picture;  // as it came: width, height, rows
    bool m_HasPicture = false;
};

#endif  // DEKI_EDITOR

}  // namespace FrameDebugLink
}  // namespace DekiRendering
