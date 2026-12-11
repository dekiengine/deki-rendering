// Agent tools for a game running on a device: change it while it runs and
// measure its frames, without building it again (device_tweak,
// device_timing), take one of its frames apart (device_frame) and see what
// its screen shows (device_screen). They talk
// to a development build through the Frame Debugger's link
// (FrameDebugLink.h), over an SSH tunnel of their own, as the Frame Debugger
// window does with its.

#include <deki-editor/CliTool.h>
#include <deki-editor/EditorRegistry.h>
#include <deki-editor/EditorSettings.h>
#include <deki-editor/ShellCommand.h>
#include "../FrameDebug.h"
#include "../FrameDebugLink.h"
#include "SerialFrame.h"

#include <nlohmann/json.hpp>

#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace DekiEditor
{
namespace
{

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;
namespace FrameDebugLink = DekiRendering::FrameDebugLink;
namespace FrameDebug = DekiRendering::FrameDebug;

// The near end of these tools' tunnel: the Frame Debugger window's is the
// port after the link's.
constexpr uint16_t kToolsPort = FrameDebugLink::kPort + 2;
constexpr const char* kLinkDeviceSetting = "FrameDebugger.Device";

/// Whether `device` is "user@host" made only of what a user and host name
/// hold: it goes into a command line.
bool LinkDeviceLooksRight(const std::string& device)
{
    const size_t at = device.find('@');
    if (at == std::string::npos || at == 0 || at + 1 >= device.size())
    {
        return false;
    }
    return std::all_of(device.begin(), device.end(),
                       [](unsigned char c) { return std::isalnum(c) || c == '@' || c == '.' || c == '-' || c == '_'; });
}

std::string LinkSshProgram()
{
#ifdef _WIN32
    const char* own = "C:/Windows/System32/OpenSSH/ssh.exe";
    std::error_code ec;
    if (std::filesystem::exists(own, ec))
    {
        return std::string("\"") + own + "\"";
    }
#endif
    return "ssh";
}

/// The tools' one link to a device: the tunnel, on a thread of its own, and
/// the connection through it. The editor never waits for the tunnel's
/// thread: a tunnel given up is told to stop and left to end by itself, as
/// the SSH program behind it may take its time.
class DeviceLink
{
public:
    ~DeviceLink() { Finish(); }

    /// Closes the link and waits for every tunnel's thread. Each was told to
    /// stop, so its SSH job is killed and it ends within moments: waited for,
    /// so the package never unloads under it. Called by the package's
    /// shutdown, before its DLL is unloaded: waiting in the DLL's own
    /// teardown could wait forever, as a thread cannot end while a DLL is
    /// being unloaded.
    void Finish()
    {
        Close();
        for (Ending& ending : m_Abandoned)
        {
            ending.thread.join();
        }
        m_Abandoned.clear();
    }

    /// Connected to `device`'s game, opening the tunnel when it is not open;
    /// waits up to about ten seconds. `error` says why not.
    bool Ensure(const std::string& device, std::string& error)
    {
        if (!LinkDeviceLooksRight(device))
        {
            error = "the device must be user@host, e.g. root@192.168.0.133 (or set it once in the Frame Debugger)";
            return false;
        }
        if (device != m_Device)
        {
            Close();
            m_Device = device;
        }
        if (m_Client.Connected() && m_Client.Poll())
        {
            return true;
        }
        // A tunnel that ended, or one up through which the game no longer
        // answers (it was started again): a new one.
        if (!m_Tunnel || m_Tunnel->ended || m_Tries > 0)
        {
            Open();
        }
        ++m_Tries;
        const Clock::time_point until = Clock::now() + std::chrono::seconds(10);
        while (Clock::now() < until)
        {
            if (m_Client.Connect(kToolsPort) && m_Client.Poll())
            {
                m_Tries = 0;
                return true;
            }
            m_Client.Close();
            if (m_Tunnel->ended)
            {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        std::lock_guard<std::mutex> lock(m_Tunnel->lock);
        error = "no connection to the game on " + device + ": it must be a development build, running" +
                (m_Tunnel->says.empty() ? "" : " (ssh: " + m_Tunnel->says + ")");
        return false;
    }

    FrameDebugLink::Client& Client() { return m_Client; }

    /// Sends `line` and waits for its reply, up to `seconds`.
    bool Ask(const std::string& line, double seconds, std::string& reply)
    {
        std::string stale;
        while (m_Client.TakeReply(stale))
        {
        }
        if (!m_Client.SendCommand(line))
        {
            reply = "the connection to the game went";
            return false;
        }
        const Clock::time_point until = Clock::now() + std::chrono::milliseconds(static_cast<long long>(seconds * 1000));
        while (Clock::now() < until)
        {
            if (!m_Client.Poll())
            {
                reply = "the connection to the game went";
                return false;
            }
            if (m_Client.TakeReply(reply))
            {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        reply = "no reply in time";
        return false;
    }

    void Close()
    {
        m_Client.Close();
        Abandon();
    }

private:
    /// What a tunnel's thread and the editor share; the thread keeps it alive
    /// as long as it runs.
    struct Tunnel
    {
        std::atomic<bool> stop{ false };
        std::atomic<bool> ended{ false };
        std::mutex lock;
        std::string says;
    };

    /// A tunnel given up: told to stop, its thread joined once it has ended
    /// (or as the link goes, as its thread runs this package's code).
    struct Ending
    {
        std::thread thread;
        std::shared_ptr<Tunnel> tunnel;
    };

    /// Tells the tunnel to stop, without waiting for it; joins those that
    /// have ended.
    void Abandon()
    {
        if (m_Tunnel)
        {
            m_Tunnel->stop = true;
            m_Abandoned.push_back({ std::move(m_Thread), m_Tunnel });
            m_Tunnel.reset();
        }
        for (size_t i = 0; i < m_Abandoned.size();)
        {
            if (m_Abandoned[i].tunnel->ended)
            {
                m_Abandoned[i].thread.join();
                m_Abandoned.erase(m_Abandoned.begin() + static_cast<std::ptrdiff_t>(i));
            }
            else
            {
                ++i;
            }
        }
    }

    void Open()
    {
        m_Client.Close();
        Abandon();
        char command[512];
        std::snprintf(command, sizeof(command),
                      "%s -N -C -o BatchMode=yes -o ExitOnForwardFailure=yes -o ConnectTimeout=8 "
                      "-o ServerAliveInterval=5 -o StrictHostKeyChecking=accept-new -L %u:127.0.0.1:%u %s",
                      LinkSshProgram().c_str(), static_cast<unsigned>(kToolsPort),
                      static_cast<unsigned>(FrameDebugLink::kPort), m_Device.c_str());
        auto tunnel = std::make_shared<Tunnel>();
        m_Tunnel = tunnel;
        const std::string line = command;
        m_Thread = std::thread(
            [tunnel, line]
            {
                RunShellCommand(
                    line, std::string(),
                    [tunnel](const std::string& out)
                    {
                        std::lock_guard<std::mutex> lock(tunnel->lock);
                        tunnel->says = out;
                    },
                    &tunnel->stop);
                tunnel->ended = true;
            });
        // Its port takes a moment to open.
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
    }

    std::string m_Device;
    FrameDebugLink::Client m_Client;
    std::shared_ptr<Tunnel> m_Tunnel;
    std::thread m_Thread;
    std::vector<Ending> m_Abandoned;
    int m_Tries = 0;  // connections failed through the tunnel open now
};

DeviceLink& Link()
{
    static DeviceLink s_Link;
    return s_Link;
}

/// The device from the arguments, else the one the Frame Debugger last used.
std::string DeviceOf(const json& args)
{
    if (args.contains("device") && args["device"].is_string())
    {
        return args["device"].get<std::string>();
    }
    return EditorSettings::GetString(kLinkDeviceSetting, "");
}

/// Sends each of `lines`, collecting the replies; false at the first that
/// failed to come.
bool SendTweaks(const json& lines, json& replies, std::string& error)
{
    if (!lines.is_array())
    {
        return true;
    }
    for (const json& line : lines)
    {
        if (!line.is_string())
        {
            continue;
        }
        std::string reply;
        if (!Link().Ask(line.get<std::string>(), 5.0, reply))
        {
            error = line.get<std::string>() + ": " + reply;
            return false;
        }
        replies.push_back(reply);
    }
    return true;
}

constexpr const char* kLinkTweakHelp =
    "Lines (changes made at once, kept until the game restarts): `hide <path>`, `show <path>`, "
    "`set <path> <Component> <field> <number>` (number, bool 0/1 or enum value), `fps <n>` (frame rate aimed "
    "for; 0 for no limit), `move <path> <x> <y> <z>`, `turn <path> <x> <y>` (radians about x and y), `where "
    "<path>` (says the move and turn lines that put it back). A path is names from the scene's top, '/' between (\"Root/Ground/Objects\"), in "
    "double quotes when a name has spaces; a "
    "component its full class name (\"DekiRendering::Light\").";

class DeviceTweakTool : public CliTool
{
public:
    const char* GetToolName() const override { return "device_tweak"; }
    const char* GetToolDescription() const override
    {
        return "Change a game running on a device (a development build) while it runs, over the Frame Debugger's "
               "link through SSH: hide or show objects, set fields, set the frame rate aimed for. Returns what "
               "each line did.";
    }
    const char* GetInputSchema() const override
    {
        return R"JSON({"type":"object","properties":{
"device":{"type":"string","description":"user@host; default: the Frame Debugger's device"},
"lines":{"type":"array","items":{"type":"string"},"description":"hide <path> | show <path> | set <path> <Component> <field> <number> (a vector's part as field.x, .y or .z) | fps <n> | move <path> <x> <y> <z> | turn <path> <x> <y> | where <path>"}},
"required":["lines"]})JSON";
    }
    bool Run(const CliToolContext&, const std::string& argsJson, std::string& resultJson, std::string& error) override
    {
        const json args = json::parse(argsJson, nullptr, false);
        if (!args.is_object() || !Link().Ensure(DeviceOf(args), error))
        {
            error = error.empty() ? "needs lines" : error;
            return false;
        }
        json replies = json::array();
        if (!SendTweaks(args.value("lines", json::array()), replies, error))
        {
            return false;
        }
        resultJson = json{ { "replies", replies }, { "help", kLinkTweakHelp } }.dump();
        return true;
    }
};
REGISTER_EDITOR(DeviceTweakTool)

class DeviceTimingTool : public CliTool
{
public:
    const char* GetToolName() const override { return "device_timing"; }
    const char* GetToolDescription() const override
    {
        return "Measure a game running on a device (a development build): its frames over `seconds` after "
               "`settle`, as the game itself times them (average, median, 95th percentile and longest frame, "
               "fps, and the engine's update, render and present), and the GPU's own counters a frame where a "
               "package reads them (\"gpu\": deki-mali on a Mali; else \"gpuMissing\" says why). `lines` are "
               "device_tweak changes made first, so a variant takes seconds: e.g. [\"fps 0\", \"hide Root/Ground/Grass\"]. Changes stay until "
               "undone (show, set back) or the game restarts.";
    }
    const char* GetInputSchema() const override
    {
        return R"JSON({"type":"object","properties":{
"device":{"type":"string","description":"user@host; default: the Frame Debugger's device"},
"lines":{"type":"array","items":{"type":"string"},"description":"device_tweak lines made before measuring"},
"settle":{"type":"number","description":"Seconds to wait after the changes (default 1)"},
"seconds":{"type":"number","description":"Seconds to measure (default 4)"}}})JSON";
    }
    bool Run(const CliToolContext&, const std::string& argsJson, std::string& resultJson, std::string& error) override
    {
        json args = json::parse(argsJson, nullptr, false);
        if (!args.is_object())
        {
            args = json::object();
        }
        if (!Link().Ensure(DeviceOf(args), error))
        {
            return false;
        }
        json replies = json::array();
        if (!SendTweaks(args.value("lines", json::array()), replies, error))
        {
            return false;
        }
        const double settle = std::clamp(args.value("settle", 1.0), 0.0, 30.0);
        const double seconds = std::clamp(args.value("seconds", 4.0), 0.5, 60.0);
        const Clock::time_point until = Clock::now() + std::chrono::milliseconds(static_cast<long long>(settle * 1000));
        while (Clock::now() < until)
        {
            Link().Client().Poll();
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        char line[64];
        std::snprintf(line, sizeof(line), "timing %.2f", seconds);
        std::string reply;
        if (!Link().Ask(line, seconds + 5.0, reply))
        {
            error = "timing: " + reply;
            return false;
        }
        json timing = json::parse(reply, nullptr, false);
        if (timing.is_discarded())
        {
            error = "timing: " + reply;
            return false;
        }
        timing["changes"] = replies;
        resultJson = timing.dump();
        return true;
    }
};
REGISTER_EDITOR(DeviceTimingTool)

class DeviceFrameTool : public CliTool
{
public:
    const char* GetToolName() const override { return "device_frame"; }
    const char* GetToolDescription() const override
    {
        return "Take one frame of a game running on a device (a development build) apart, as the Frame Debugger "
               "does: its steps, each with what the GPU took for its draws (each draw timed alone, which shows "
               "what a draw costs, not what removing it saves) and the CPU for the 2D, the costliest first, with "
               "their draw calls. The game pauses on the frame and goes on after. Pictures are left out. A board "
               "on a serial port (an ESP32, port COM7 or /dev/ttyACM0) draws the frame whole for it, strips or "
               "not, and its CPU times are the board's own; it sends the frame at `baud`, a few seconds to a "
               "minute for a big screen. Close the Serial Monitor first if it has the port open.";
    }
    const char* GetInputSchema() const override
    {
        return R"JSON({"type":"object","properties":{
"device":{"type":"string","description":"user@host; default: the Frame Debugger's device"},
"port":{"type":"string","description":"A board's serial port (COM7, /dev/ttyACM0) instead of user@host"},
"baud":{"type":"integer","description":"With port: the rate the board sends the frame at (default 921600; 0 keeps 115200)"},
"top":{"type":"integer","description":"Steps and draws listed, the costliest first (default 20)"}}})JSON";
    }
    bool Run(const CliToolContext&, const std::string& argsJson, std::string& resultJson, std::string& error) override
    {
        json args = json::parse(argsJson, nullptr, false);
        if (!args.is_object())
        {
            args = json::object();
        }
        FrameDebug::Capture capture;
        std::string port = args.value("port", std::string());
        if (port.empty() && SerialFrame::IsPort(DeviceOf(args)))
        {
            port = DeviceOf(args);
        }
        if (!port.empty())
        {
            // A board on a serial port: the frame comes as it is drawn.
            const int baud = std::clamp(args.value("baud", static_cast<int>(SerialFrame::kFastBaud)), 0, 8000000);
            const Clock::time_point started = Clock::now();
            const bool taken = SerialFrame::Take(port, static_cast<unsigned>(baud), 300000, capture, error);
            std::string ignored;
            SerialFrame::Continue(port, ignored);
            if (!taken)
            {
                return false;
            }
            DescribeFrame(capture, args, resultJson);
            json result = json::parse(resultJson);
            result["port"] = port;
            result["seconds"] = std::chrono::duration<double>(Clock::now() - started).count();
            resultJson = result.dump();
            return true;
        }
        if (!Link().Ensure(DeviceOf(args), error))
        {
            return false;
        }
        FrameDebugLink::Client& client = Link().Client();
        while (client.TakeCapture(capture))
        {
        }
        if (!client.Send(FrameDebugLink::kTake))
        {
            error = "the connection to the game went";
            return false;
        }
        bool taken = false;
        const Clock::time_point until = Clock::now() + std::chrono::seconds(90);
        while (Clock::now() < until && client.Poll())
        {
            if (client.TakeCapture(capture))
            {
                taken = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        client.Send(FrameDebugLink::kContinue);
        if (!taken)
        {
            error = "no frame came from the game in time";
            return false;
        }
        DescribeFrame(capture, args, resultJson);
        return true;
    }

private:
    /// The frame's steps, the costliest first, as JSON.
    static void DescribeFrame(const FrameDebug::Capture& capture, const json& args, std::string& resultJson)
    {
        const size_t top = static_cast<size_t>(std::clamp(args.value("top", 20), 1, 500));
        std::vector<const FrameDebug::Step*> steps;
        double gpu = 0.0, cpu = 0.0;
        for (const FrameDebug::Step& step : capture.steps)
        {
            steps.push_back(&step);
            gpu += std::max(step.gpuMs, 0.0f);
            cpu += std::max(step.cpuMs, 0.0f);
        }
        std::stable_sort(steps.begin(), steps.end(), [](const FrameDebug::Step* a, const FrameDebug::Step* b)
                         { return std::max(a->gpuMs, a->cpuMs) > std::max(b->gpuMs, b->cpuMs); });
        json listed = json::array();
        for (size_t i = 0; i < steps.size() && i < top; ++i)
        {
            const FrameDebug::Step& step = *steps[i];
            std::vector<const FrameDebug::DrawCall*> draws;
            for (const FrameDebug::DrawCall& draw : step.draws)
            {
                draws.push_back(&draw);
            }
            std::stable_sort(draws.begin(), draws.end(), [](const FrameDebug::DrawCall* a, const FrameDebug::DrawCall* b)
                             { return a->gpuMs > b->gpuMs; });
            json drawList = json::array();
            uint32_t triangles = 0;
            for (const FrameDebug::DrawCall* draw : draws)
            {
                triangles += draw->triangles;
                if (drawList.size() < top)
                {
                    drawList.push_back(json{ { "name", draw->name },
                                             { "object", draw->object },
                                             { "triangles", draw->triangles },
                                             { "gpuMs", draw->gpuMs } });
                }
            }
            listed.push_back(json{ { "name", step.name },
                                   { "object", step.object },
                                   { "target", step.target },
                                   { "gpuMs", step.gpuMs },
                                   { "cpuMs", step.cpuMs },
                                   { "drawCount", step.draws.size() },
                                   { "triangles", triangles },
                                   { "draws", drawList } });
        }
        resultJson = json{ { "steps", capture.steps.size() },
                           { "gpuMsAlone", gpu },
                           { "cpuMs", cpu },
                           { "complete", !capture.full },
                           { "costliest", listed } }
                         .dump();
    }
};
REGISTER_EDITOR(DeviceFrameTool)

class DeviceScreenTool : public CliTool
{
public:
    const char* GetToolName() const override { return "device_screen"; }
    const char* GetToolDescription() const override
    {
        return "Take a screenshot of a game running on a device (a development build) over SSH: the next frame "
               "as its screen shows it, saved as a PNG. `lines` are device_tweak changes made first. (A board on a "
               "serial port: device_screenshot.)";
    }
    const char* GetInputSchema() const override
    {
        return R"JSON({"type":"object","properties":{
"device":{"type":"string","description":"user@host; default: the Frame Debugger's device"},
"path":{"type":"string","description":"Where the PNG goes; default: generated/device_screen.png in the project"},
"lines":{"type":"array","items":{"type":"string"},"description":"device_tweak lines made before it"},
"settle":{"type":"number","description":"Seconds to wait after the changes (default 0.5)"}}})JSON";
    }
    bool Run(const CliToolContext& context, const std::string& argsJson, std::string& resultJson,
             std::string& error) override
    {
        json args = json::parse(argsJson, nullptr, false);
        if (!args.is_object())
        {
            args = json::object();
        }
        if (!Link().Ensure(DeviceOf(args), error))
        {
            return false;
        }
        json replies = json::array();
        if (!SendTweaks(args.value("lines", json::array()), replies, error))
        {
            return false;
        }
        const double settle = std::clamp(args.value("settle", replies.empty() ? 0.0 : 0.5), 0.0, 30.0);
        const Clock::time_point settled =
            Clock::now() + std::chrono::milliseconds(static_cast<long long>(settle * 1000));
        while (Clock::now() < settled)
        {
            Link().Client().Poll();
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        FrameDebugLink::Client& client = Link().Client();
        std::vector<uint8_t> rgb;
        int width = 0, height = 0;
        while (client.TakePicture(rgb, width, height))
        {
        }
        std::string reply;
        while (client.TakeReply(reply))
        {
        }
        if (!client.SendCommand("screenshot"))
        {
            error = "the connection to the game went";
            return false;
        }
        // A frame of a few hundred KB, over Wi-Fi.
        const Clock::time_point until = Clock::now() + std::chrono::seconds(30);
        bool taken = false;
        while (Clock::now() < until && !taken)
        {
            if (!client.Poll())
            {
                error = "the connection to the game went";
                return false;
            }
            taken = client.TakePicture(rgb, width, height);
            if (!taken && client.TakeReply(reply))
            {
                error = "screenshot: " + reply;
                return false;
            }
            if (!taken)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }
        if (!taken)
        {
            error = "no screenshot came from the game in time";
            return false;
        }

        std::filesystem::path path = args.value("path", std::string());
        if (path.empty())
        {
            if (context.projectPath.empty())
            {
                error = "needs a path: no project is open";
                return false;
            }
            path = std::filesystem::path(context.projectPath) / "generated" / "device_screen.png";
        }
        std::error_code made;
        std::filesystem::create_directories(path.parent_path(), made);
        if (!stbi_write_png(path.string().c_str(), width, height, 3, rgb.data(), width * 3))
        {
            error = "could not write " + path.string();
            return false;
        }
        resultJson = json{ { "path", path.generic_string() },
                           { "width", width },
                           { "height", height },
                           { "changes", replies } }
                         .dump();
        return true;
    }
};
REGISTER_EDITOR(DeviceScreenTool)

}  // namespace

void FinishDeviceTools()
{
    Link().Finish();
}

}  // namespace DekiEditor
