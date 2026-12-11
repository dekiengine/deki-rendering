// Editor-only translation unit (a firmware build compiles nothing from it).
#ifdef DEKI_EDITOR

#include "SerialFrame.h"

#include <deki-editor/SerialPorts.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace DekiEditor
{
namespace SerialFrame
{

namespace
{

constexpr char kBaud[] = "DEKI:FRAME:BAUD ";
constexpr char kBegin[] = "DEKI:FRAME:BEGIN";
constexpr char kEnd[] = "DEKI:FRAME:END ";
constexpr char kError[] = "DEKI:FRAME:ERROR";

uint32_t Crc32(const uint8_t* data, size_t size)
{
    static uint32_t table[256];
    static bool made = false;
    if (!made)
    {
        for (uint32_t i = 0; i < 256; ++i)
        {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k)
            {
                c = (c & 1u) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            }
            table[i] = c;
        }
        made = true;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i)
    {
        crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

int Base64Value(char c)
{
    if (c >= 'A' && c <= 'Z')
    {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z')
    {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9')
    {
        return c - '0' + 52;
    }
    if (c == '+')
    {
        return 62;
    }
    if (c == '/')
    {
        return 63;
    }
    return -1;
}

// A line of base64, appended to `out`. False when it is not one.
bool AppendBase64(const char* text, size_t length, std::vector<uint8_t>& out)
{
    if (length % 4 != 0)
    {
        return false;
    }
    for (size_t i = 0; i < length; i += 4)
    {
        int v[4];
        int pads = 0;
        for (int k = 0; k < 4; ++k)
        {
            const char c = text[i + k];
            if (c == '=')
            {
                v[k] = 0;
                ++pads;
            }
            else if ((v[k] = Base64Value(c)) < 0 || pads > 0)
            {
                return false;
            }
        }
        const uint32_t word = (static_cast<uint32_t>(v[0]) << 18) | (static_cast<uint32_t>(v[1]) << 12) |
                              (static_cast<uint32_t>(v[2]) << 6) | static_cast<uint32_t>(v[3]);
        out.push_back(static_cast<uint8_t>(word >> 16));
        if (pads < 2)
        {
            out.push_back(static_cast<uint8_t>(word >> 8));
        }
        if (pads < 1)
        {
            out.push_back(static_cast<uint8_t>(word));
        }
    }
    return true;
}

}

bool IsPort(const std::string& device)
{
    if (device.rfind("/dev/", 0) == 0)
    {
        return true;
    }
    if (device.size() > 3 && (device[0] == 'C' || device[0] == 'c') && (device[1] == 'O' || device[1] == 'o') &&
        (device[2] == 'M' || device[2] == 'm'))
    {
        return std::all_of(device.begin() + 3, device.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
    }
    return false;
}

bool Parse(const std::string& received, DekiRendering::FrameDebug::Capture& out, std::string& error)
{
    const size_t begin = received.find(kBegin);
    if (begin == std::string::npos)
    {
        const size_t failed = received.find(kError);
        if (failed != std::string::npos)
        {
            const size_t eol = received.find_first_of("\r\n", failed);
            error = "the board: " + received.substr(failed + sizeof(kError),
                                                    eol == std::string::npos ? std::string::npos
                                                                             : eol - failed - sizeof(kError));
            return false;
        }
        error = "the board did not answer DEKI:FRAME: it needs a development build (build_firmware with "
                "development) whose firmware knows the Frame Debugger";
        return false;
    }
    std::vector<uint8_t> bytes;
    bool ended = false;
    uint32_t crc = 0;
    size_t size = 0;
    size_t at = received.find('\n', begin);
    while (at != std::string::npos && at < received.size())
    {
        ++at;
        size_t eol = received.find('\n', at);
        if (eol == std::string::npos)
        {
            eol = received.size();
        }
        size_t length = eol - at;
        if (length > 0 && received[at + length - 1] == '\r')
        {
            --length;
        }
        const char* line = received.data() + at;
        if (length > 1 && line[0] == '~')
        {
            if (!AppendBase64(line + 1, length - 1, bytes))
            {
                error = "the frame came garbled (a line of it is not base64): try again, or a slower rate";
                return false;
            }
        }
        else if (length >= sizeof(kEnd) - 1 && std::memcmp(line, kEnd, sizeof(kEnd) - 1) == 0)
        {
            const std::string rest(line + sizeof(kEnd) - 1, length - (sizeof(kEnd) - 1));
            char* next = nullptr;
            crc = static_cast<uint32_t>(std::strtoul(rest.c_str(), &next, 16));
            size = static_cast<size_t>(std::strtoull(next, nullptr, 10));
            ended = true;
            break;
        }
        else if (length >= sizeof(kError) - 1 && std::memcmp(line, kError, sizeof(kError) - 1) == 0)
        {
            error = "the board: " + std::string(line + sizeof(kError), length > sizeof(kError) ? length - sizeof(kError) : 0);
            return false;
        }
        at = eol;
    }
    if (!ended)
    {
        error = "the frame was cut short (" + std::to_string(bytes.size()) + " bytes came)";
        return false;
    }
    if (bytes.size() != size || Crc32(bytes.data(), bytes.size()) != crc)
    {
        error = "the frame came garbled (" + std::to_string(bytes.size()) + " of " + std::to_string(size) +
                " bytes, or its CRC does not match): try again, or a slower rate";
        return false;
    }
    if (!DekiRendering::FrameDebug::UnpackStream(bytes.data(), bytes.size(), out))
    {
        error = "the frame's bytes are not one the editor reads: the firmware and the editor differ";
        return false;
    }
    return true;
}

bool Take(const std::string& port, unsigned baud, int timeoutMs, DekiRendering::FrameDebug::Capture& out,
          std::string& error, std::atomic<size_t>* received)
{
    // The end, or an error, once its line is whole. What came is searched
    // from where the last look stopped: a frame is megabytes.
    size_t looked = 0;
    bool finished = false;
    auto done = [&](const std::string& text)
    {
        if (received)
        {
            received->store(text.size());
        }
        if (finished)
        {
            return true;
        }
        size_t from = looked > 32 ? looked - 32 : 0;
        looked = text.size();
        for (const char* mark : { kEnd, kError })
        {
            const size_t at = text.find(mark, from);
            if (at == std::string::npos)
            {
                continue;
            }
            if (text.find('\n', at) != std::string::npos)
            {
                finished = true;
                return true;
            }
            // look at it again once its line is whole
            looked = std::min(looked, at + 32);
        }
        return false;
    };
    // The board says when it moves to the fast rate; this end follows.
    bool moved = false;
    size_t rateLooked = 0;
    auto rateFor = [&](const std::string& text) -> unsigned
    {
        if (moved)
        {
            return 0;
        }
        const size_t from = rateLooked > 32 ? rateLooked - 32 : 0;
        rateLooked = text.size();
        const size_t at = text.find(kBaud, from);
        if (at == std::string::npos)
        {
            return 0;
        }
        const size_t eol = text.find('\n', at);
        if (eol == std::string::npos)
        {
            // look again once the line is whole
            rateLooked = at;
            return 0;
        }
        moved = true;
        return static_cast<unsigned>(std::strtoul(text.c_str() + at + sizeof(kBaud) - 1, nullptr, 10));
    };
    const std::string request = baud > 0 ? "\nDEKI:FRAME " + std::to_string(baud) + "\n" : std::string("\nDEKI:FRAME\n");
    std::string text;
    if (!SerialExchange(port, request, done, timeoutMs, text, error, rateFor))
    {
        return false;
    }
    if (!finished && text.find(kBegin) != std::string::npos)
    {
        error = "the frame did not all come in time (" + std::to_string(text.size()) + " bytes came)";
        return false;
    }
    return Parse(text, out, error);
}

bool Continue(const std::string& port, std::string& error)
{
    std::string text;
    auto done = [](const std::string& t)
    {
        return t.find("DEKI:FRAME:CONTINUED") != std::string::npos || t.find(kError) != std::string::npos;
    };
    if (!SerialExchange(port, "\nDEKI:FRAME:CONTINUE\n", done, 3000, text, error))
    {
        return false;
    }
    if (text.find("DEKI:FRAME:CONTINUED") == std::string::npos)
    {
        error = text.find(kError) != std::string::npos ? "the board: it is not a development build"
                                                       : "the board did not answer DEKI:FRAME:CONTINUE";
        return false;
    }
    return true;
}

}
}

// DEKI_EDITOR
#endif
