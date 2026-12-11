#pragma once

// The Frame Debugger over a board's serial port: for a development build on
// a board with no network to reach it by (an ESP32), which answers
// DEKI:FRAME by drawing its next frame whole and sending it step by step as
// it draws (deki-esp32-integration's ESP32ScreenCapture.h has the protocol).
// The window and device_frame use it where the device is a port, not
// user@host.

#include "../FrameDebug.h"

#include <atomic>
#include <cstddef>
#include <string>

namespace DekiEditor
{
namespace SerialFrame
{

/// The rate a frame is sent at. A CH340 bridge loses characters at 2 Mbaud
/// and none here, and a board takes a frame apart slower than this sends it
/// anyway. A board on the chip's own USB port ignores it.
constexpr unsigned kFastBaud = 921600;

/// Whether `device` names a serial port (COM7, /dev/ttyACM0) rather than
/// user@host.
bool IsPort(const std::string& device);

/// Takes a frame from the board on `port`: it draws its next frame whole,
/// sends it at `baud` (0: as the port is, 115200) and pauses on it until
/// Continue. `received`, when given, counts the bytes come so far, for a
/// progress bar. Blocks for as long as that takes, up to `timeoutMs`: call
/// it off the main thread.
bool Take(const std::string& port, unsigned baud, int timeoutMs, DekiRendering::FrameDebug::Capture& out,
          std::string& error, std::atomic<size_t>* received = nullptr);

/// Lets the board on `port` go on from a frame taken. Blocks briefly.
bool Continue(const std::string& port, std::string& error);

/// Reads a board's answer to DEKI:FRAME (everything after the request, log
/// lines and all) into a capture. False, with why, when it is not a whole
/// frame or its CRC does not match.
bool Parse(const std::string& received, DekiRendering::FrameDebug::Capture& out, std::string& error);

}
}
