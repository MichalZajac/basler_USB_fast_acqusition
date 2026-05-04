#include <pylon/PylonIncludes.h>
#include <pylon/AcquireContinuousConfiguration.h>

#include <array>
#include <atomic>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <dirent.h>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace Pylon;
using namespace GenApi;

namespace
{

constexpr size_t kNoSlot = std::numeric_limits<size_t>::max();
constexpr int64_t kDefaultSharedUsbControllerBudget = 320000000;
std::atomic<bool> g_stop_requested{false};

void SignalHandler(int)
{
    g_stop_requested.store(true);
}

struct Options
{
    size_t camera_count = 2;
    size_t max_num_buffer = 4;
    int64_t max_transfer_size = -1;
    int64_t num_max_queued_urbs = -1;
    int64_t throughput_limit = 0;
    bool throughput_limit_force_off = false;
    int64_t throughput_budget = 0;
    int64_t shared_usb_controller_budget = kDefaultSharedUsbControllerBudget;
    double target_fps = 0.0;
    double duration_seconds = 0.0;
    std::string forced_pixel_format;
    std::vector<std::string> serials;
    std::vector<std::string> sink_candidates{"xvimagesink", "ximagesink", "autovideosink"};
};

[[noreturn]] void FailUsage(const std::string& message, const char* argv0)
{
    std::ostringstream os;
    os << message << "\n\n"
       << "Usage: " << argv0 << " [options]\n"
       << "  --count N                 Number of cameras to use (default: 2)\n"
       << "  --serial SERIAL           Select a specific camera serial, repeatable\n"
       << "  --sink NAME[,NAME...]     Preferred GStreamer sink(s)\n"
       << "  --pixel-format NAME       Force a camera pixel format\n"
       << "  --max-buffers N           Pylon MaxNumBuffer value (default: 4)\n"
       << "  --max-transfer-size BYTES Optional USB MaxTransferSize override\n"
       << "  --num-urbs N              Optional USB NumMaxQueuedUrbs override\n"
       << "  --throughput-limit BYTES  Per-camera DeviceLinkThroughputLimit, -1 force off, 0 auto (default)\n"
       << "  --throughput-budget BYTES Total throughput budget to split across cameras\n"
       << "  --usb-controller-budget BYTES  Auto FPS budget per shared USB3 controller (default: "
       << kDefaultSharedUsbControllerBudget << ")\n"
       << "  --target-fps FPS          Cap each camera's AcquisitionFrameRate to FPS (0 = max)\n"
       << "  --duration SEC            Run for a fixed number of seconds\n"
       << "  --help                    Show this message\n";
    throw std::runtime_error(os.str());
}

std::vector<std::string> Split(const std::string& text, char delimiter)
{
    std::vector<std::string> parts;
    std::string current;
    std::istringstream input(text);
    while (std::getline(input, current, delimiter))
    {
        if (!current.empty())
        {
            parts.push_back(current);
        }
    }
    return parts;
}

Options ParseArgs(int argc, char** argv)
{
    Options options;

    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        auto need_value = [&](const char* flag) -> std::string {
            if (i + 1 >= argc)
            {
                FailUsage(std::string("Missing value for ") + flag, argv[0]);
            }
            return argv[++i];
        };

        if (arg == "--help")
        {
            FailUsage("", argv[0]);
        }
        else if (arg == "--count")
        {
            options.camera_count = static_cast<size_t>(std::stoul(need_value("--count")));
        }
        else if (arg == "--serial")
        {
            options.serials.push_back(need_value("--serial"));
        }
        else if (arg == "--sink")
        {
            options.sink_candidates = Split(need_value("--sink"), ',');
            if (options.sink_candidates.empty())
            {
                FailUsage("At least one sink name is required", argv[0]);
            }
        }
        else if (arg == "--pixel-format")
        {
            options.forced_pixel_format = need_value("--pixel-format");
        }
        else if (arg == "--max-buffers")
        {
            options.max_num_buffer = static_cast<size_t>(std::stoul(need_value("--max-buffers")));
        }
        else if (arg == "--max-transfer-size")
        {
            options.max_transfer_size = std::stoll(need_value("--max-transfer-size"));
        }
        else if (arg == "--num-urbs")
        {
            options.num_max_queued_urbs = std::stoll(need_value("--num-urbs"));
        }
        else if (arg == "--throughput-limit")
        {
            const int64_t value = std::stoll(need_value("--throughput-limit"));
            if (value < 0)
            {
                options.throughput_limit_force_off = true;
                options.throughput_limit = 0;
            }
            else
            {
                options.throughput_limit_force_off = false;
                options.throughput_limit = value;
            }
        }
        else if (arg == "--throughput-budget")
        {
            options.throughput_budget = std::stoll(need_value("--throughput-budget"));
        }
        else if (arg == "--usb-controller-budget")
        {
            options.shared_usb_controller_budget = std::stoll(need_value("--usb-controller-budget"));
        }
        else if (arg == "--target-fps")
        {
            options.target_fps = std::stod(need_value("--target-fps"));
        }
        else if (arg == "--duration")
        {
            options.duration_seconds = std::stod(need_value("--duration"));
        }
        else
        {
            FailUsage("Unknown argument: " + arg, argv[0]);
        }
    }

    if (options.camera_count == 0)
    {
        throw std::runtime_error("--count must be greater than zero");
    }
    if (!options.serials.empty())
    {
        options.camera_count = options.serials.size();
    }
    if (options.max_num_buffer < 2)
    {
        throw std::runtime_error("--max-buffers must be at least 2");
    }
    if (options.throughput_budget < 0)
    {
        throw std::runtime_error("--throughput-budget must be non-negative");
    }
    if (options.shared_usb_controller_budget < 0)
    {
        throw std::runtime_error("--usb-controller-budget must be non-negative");
    }
    if (options.throughput_limit > 0 && options.throughput_budget > 0)
    {
        throw std::runtime_error("Use either --throughput-limit or --throughput-budget, not both");
    }
    if (options.target_fps < 0.0)
    {
        throw std::runtime_error("--target-fps must be non-negative");
    }
    return options;
}

std::string Join(const std::vector<std::string>& values, std::string_view delimiter)
{
    std::ostringstream os;
    for (size_t i = 0; i < values.size(); ++i)
    {
        if (i != 0)
        {
            os << delimiter;
        }
        os << values[i];
    }
    return os.str();
}

std::string Trim(std::string text)
{
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == '\t' || text.back() == ' '))
    {
        text.pop_back();
    }
    size_t first = 0;
    while (first < text.size() && (text[first] == '\n' || text[first] == '\r' || text[first] == '\t' || text[first] == ' '))
    {
        ++first;
    }
    if (first > 0)
    {
        text.erase(0, first);
    }
    return text;
}

std::optional<std::string> ReadTextFile(const std::string& path)
{
    std::ifstream input(path);
    if (!input)
    {
        return std::nullopt;
    }

    std::ostringstream os;
    os << input.rdbuf();
    return Trim(os.str());
}

std::optional<int64_t> ReadInt64File(const std::string& path)
{
    const auto text = ReadTextFile(path);
    if (!text || text->empty())
    {
        return std::nullopt;
    }
    try
    {
        return std::stoll(*text);
    }
    catch (const std::exception&)
    {
        return std::nullopt;
    }
}

struct UsbCameraLocation
{
    std::string sysfs_name;
    std::string bus;
    std::string controller;
};

struct CameraTopology
{
    bool detected = false;
    std::string sysfs_name;
    std::string bus;
    std::string controller;
    size_t controller_camera_count = 1;
};

std::map<std::string, UsbCameraLocation> DiscoverUsbCamerasBySerial()
{
    std::map<std::string, UsbCameraLocation> cameras;
    DIR* dir = opendir("/sys/bus/usb/devices");
    if (!dir)
    {
        return cameras;
    }

    while (dirent* entry = readdir(dir))
    {
        const std::string name = entry->d_name;
        if (name == "." || name == ".." || name.rfind("usb", 0) == 0)
        {
            continue;
        }

        const std::string base = "/sys/bus/usb/devices/" + name;
        const auto serial = ReadTextFile(base + "/serial");
        const auto busnum = ReadTextFile(base + "/busnum");
        if (!serial || serial->empty() || !busnum || busnum->empty())
        {
            continue;
        }

        const std::string root = "/sys/bus/usb/devices/usb" + *busnum;
        UsbCameraLocation location;
        location.sysfs_name = name;
        location.bus = *busnum;
        location.controller = ReadTextFile(root + "/serial").value_or("bus" + *busnum);
        cameras[*serial] = location;
    }

    closedir(dir);
    return cameras;
}

int64_t ReadUsbfsMemoryMb()
{
    return ReadInt64File("/sys/module/usbcore/parameters/usbfs_memory_mb").value_or(0);
}

bool TrySetEnumValue(CEnumParameter& parameter, const std::string& value)
{
    try
    {
        return parameter.TrySetValue(value.c_str());
    }
    catch (const GenericException&)
    {
        return false;
    }
}

std::optional<int64_t> ReadIntegerNode(INodeMap& node_map, const char* name)
{
    try
    {
        CIntegerParameter parameter(node_map, name);
        if (parameter.IsValid() && IsReadable(parameter.GetNode()))
        {
            return parameter.GetValue();
        }
    }
    catch (const GenericException&)
    {
    }
    return std::nullopt;
}

std::optional<double> ReadFloatNode(INodeMap& node_map, const char* name)
{
    try
    {
        CFloatParameter parameter(node_map, name);
        if (parameter.IsValid() && IsReadable(parameter.GetNode()))
        {
            return parameter.GetValue();
        }
    }
    catch (const GenericException&)
    {
    }
    return std::nullopt;
}

std::optional<std::string> ReadEnumNode(INodeMap& node_map, const char* name)
{
    try
    {
        CEnumParameter parameter(node_map, name);
        if (parameter.IsValid() && IsReadable(parameter.GetNode()))
        {
            return parameter.ToString().c_str();
        }
    }
    catch (const GenericException&)
    {
    }
    return std::nullopt;
}

bool OverrideIntegerNode(INodeMap& node_map, const char* name, int64_t value, std::vector<std::string>& notes)
{
    try
    {
        CIntegerParameter parameter(node_map, name);
        if (parameter.IsValid() && IsWritable(parameter.GetNode()) && parameter.TrySetValue(value))
        {
            std::ostringstream os;
            os << name << '=' << parameter.GetValue();
            notes.push_back(os.str());
            return true;
        }
    }
    catch (const GenericException&)
    {
    }
    return false;
}

bool OverrideEnumNode(INodeMap& node_map, const char* name, const char* value, std::vector<std::string>& notes)
{
    try
    {
        CEnumParameter parameter(node_map, name);
        if (parameter.IsValid() && IsWritable(parameter.GetNode()) && parameter.TrySetValue(value))
        {
            std::ostringstream os;
            os << name << '=' << parameter.ToString().c_str();
            notes.push_back(os.str());
            return true;
        }
    }
    catch (const GenericException&)
    {
    }
    return false;
}

class SafeContinuousConfiguration : public CConfigurationEventHandler
{
public:
    void OnOpened(CInstantCamera& camera) override
    {
        try
        {
            INodeMap& node_map = camera.GetNodeMap();
            CConfigurationHelper::DisableAllTriggers(node_map);
            CConfigurationHelper::DisableCompression(node_map);
            CConfigurationHelper::DisableGenDC(node_map);
            CConfigurationHelper::SelectRangeComponent(node_map);

            try
            {
                CEnumParameter acquisition_mode(node_map, "AcquisitionMode");
                if (acquisition_mode.IsValid() && IsWritable(acquisition_mode.GetNode()))
                {
                    acquisition_mode.TrySetValue("Continuous");
                }
            }
            catch (const GenericException&)
            {
            }

            CConfigurationHelper::ProbePacketSize(camera.GetStreamGrabberNodeMap());
        }
        catch (const GenericException& e)
        {
            throw RUNTIME_EXCEPTION("Could not apply safe configuration. Pylon::GenericException msg=%hs", e.what());
        }
        catch (const std::exception& e)
        {
            throw RUNTIME_EXCEPTION("Could not apply safe configuration. std::exception msg=%hs", e.what());
        }
        catch (...)
        {
            throw RUNTIME_EXCEPTION("Could not apply safe configuration. Unknown exception.");
        }
    }
};

enum class CopyMode
{
    DirectBgr,
    DirectRgb,
    DirectGray,
    ConvertToBgr
};

struct OutputFormat
{
    CopyMode mode = CopyMode::ConvertToBgr;
    EPixelType pixel_type = PixelType_BGR8packed;
    std::string caps_format = "BGR";
    size_t bytes_per_pixel = 3;
    std::string description = "BGR8 (converted)";
};

OutputFormat SelectOutputFormat(EPixelType source_pixel_type)
{
    switch (source_pixel_type)
    {
    case PixelType_BGR8packed:
        return {CopyMode::DirectBgr, PixelType_BGR8packed, "BGR", 3, "BGR8 direct"};
    case PixelType_RGB8packed:
        return {CopyMode::DirectRgb, PixelType_RGB8packed, "RGB", 3, "RGB8 direct"};
    case PixelType_Mono8:
        return {CopyMode::DirectGray, PixelType_Mono8, "GRAY8", 1, "Mono8 direct"};
    default:
        return {};
    }
}

using gboolean = int;
using gsize = size_t;
using gchar = char;

struct GError
{
    uint32_t domain = 0;
    int code = 0;
    gchar* message = nullptr;
};

struct GstElement;
struct GstBuffer;
struct GstMiniObject;
struct GstAppSrc;

enum GstState
{
    GST_STATE_VOID_PENDING = 0,
    GST_STATE_NULL = 1,
    GST_STATE_READY = 2,
    GST_STATE_PAUSED = 3,
    GST_STATE_PLAYING = 4
};

enum GstStateChangeReturn
{
    GST_STATE_CHANGE_FAILURE = 0,
    GST_STATE_CHANGE_SUCCESS = 1,
    GST_STATE_CHANGE_ASYNC = 2,
    GST_STATE_CHANGE_NO_PREROLL = 3
};

using GstFlowReturn = int;
constexpr GstFlowReturn GST_FLOW_OK = 0;

std::string DescribeGError(const GError* error)
{
    if (!error || !error->message)
    {
        return "unknown GStreamer error";
    }
    return error->message;
}

std::string DescribeDlError(const char* library_name)
{
    std::ostringstream os;
    os << "failed to load " << library_name << ": " << dlerror();
    return os.str();
}

template <typename T>
bool LoadSymbol(void* handle, const char* name, T& target, std::string& error)
{
    dlerror();
    target = reinterpret_cast<T>(dlsym(handle, name));
    if (const char* dlsym_error = dlerror())
    {
        std::ostringstream os;
        os << "failed to resolve " << name << ": " << dlsym_error;
        error = os.str();
        return false;
    }
    return true;
}

class GStreamerApi
{
public:
    static GStreamerApi& Instance()
    {
        static GStreamerApi api;
        return api;
    }

    bool EnsureInitialized(std::string& error)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!LoadLocked(error))
        {
            return false;
        }
        if (initialized_)
        {
            return true;
        }

        GError* init_error = nullptr;
        if (!gst_init_check_(nullptr, nullptr, &init_error))
        {
            error = DescribeGError(init_error);
            if (init_error)
            {
                g_error_free_(init_error);
            }
            return false;
        }

        initialized_ = true;
        return true;
    }

    void Deinitialize()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (initialized_ && gst_deinit_)
        {
            gst_deinit_();
            initialized_ = false;
        }
    }

    GstElement* ParseLaunch(const std::string& description, std::string& error)
    {
        GError* parse_error = nullptr;
        GstElement* pipeline = gst_parse_launch_(description.c_str(), &parse_error);
        if (parse_error)
        {
            error = DescribeGError(parse_error);
            g_error_free_(parse_error);
            return nullptr;
        }
        return pipeline;
    }

    GstElement* BinGetByName(GstElement* pipeline, const char* name) const
    {
        return gst_bin_get_by_name_(pipeline, name);
    }

    GstStateChangeReturn ElementSetState(GstElement* element, GstState state) const
    {
        return gst_element_set_state_(element, state);
    }

    GstBuffer* BufferNewAllocate(size_t size) const
    {
        return gst_buffer_new_allocate_(nullptr, size, nullptr);
    }

    size_t BufferFill(GstBuffer* buffer, const void* data, size_t size) const
    {
        return gst_buffer_fill_(buffer, 0, data, size);
    }

    void BufferUnref(GstBuffer* buffer) const
    {
        gst_mini_object_unref_(reinterpret_cast<GstMiniObject*>(buffer));
    }

    GstFlowReturn AppSrcPushBuffer(GstAppSrc* appsrc, GstBuffer* buffer) const
    {
        return gst_app_src_push_buffer_(appsrc, buffer);
    }

    GstFlowReturn AppSrcEndOfStream(GstAppSrc* appsrc) const
    {
        return gst_app_src_end_of_stream_(appsrc);
    }

    void ObjectUnref(void* object) const
    {
        gst_object_unref_(object);
    }

private:
    using GErrorFreeFn = void (*)(GError*);
    using GstInitCheckFn = gboolean (*)(int*, char***, GError**);
    using GstDeinitFn = void (*)();
    using GstParseLaunchFn = GstElement* (*)(const gchar*, GError**);
    using GstBinGetByNameFn = GstElement* (*)(GstElement*, const gchar*);
    using GstElementSetStateFn = GstStateChangeReturn (*)(GstElement*, GstState);
    using GstBufferNewAllocateFn = GstBuffer* (*)(void*, gsize, void*);
    using GstBufferFillFn = gsize (*)(GstBuffer*, gsize, const void*, gsize);
    using GstMiniObjectUnrefFn = void (*)(GstMiniObject*);
    using GstAppSrcPushBufferFn = GstFlowReturn (*)(GstAppSrc*, GstBuffer*);
    using GstAppSrcEndOfStreamFn = GstFlowReturn (*)(GstAppSrc*);
    using GstObjectUnrefFn = void (*)(void*);

    bool LoadLocked(std::string& error)
    {
        if (loaded_)
        {
            return true;
        }
        if (load_failed_)
        {
            error = load_error_;
            return false;
        }

        glib_handle_ = dlopen("libglib-2.0.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!glib_handle_)
        {
            load_error_ = DescribeDlError("libglib-2.0.so.0");
            load_failed_ = true;
            error = load_error_;
            return false;
        }

        gst_handle_ = dlopen("libgstreamer-1.0.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!gst_handle_)
        {
            load_error_ = DescribeDlError("libgstreamer-1.0.so.0");
            load_failed_ = true;
            error = load_error_;
            return false;
        }

        gst_app_handle_ = dlopen("libgstapp-1.0.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!gst_app_handle_)
        {
            load_error_ = DescribeDlError("libgstapp-1.0.so.0");
            load_failed_ = true;
            error = load_error_;
            return false;
        }

        if (!LoadSymbol(glib_handle_, "g_error_free", g_error_free_, load_error_) ||
            !LoadSymbol(gst_handle_, "gst_init_check", gst_init_check_, load_error_) ||
            !LoadSymbol(gst_handle_, "gst_deinit", gst_deinit_, load_error_) ||
            !LoadSymbol(gst_handle_, "gst_parse_launch", gst_parse_launch_, load_error_) ||
            !LoadSymbol(gst_handle_, "gst_bin_get_by_name", gst_bin_get_by_name_, load_error_) ||
            !LoadSymbol(gst_handle_, "gst_element_set_state", gst_element_set_state_, load_error_) ||
            !LoadSymbol(gst_handle_, "gst_buffer_new_allocate", gst_buffer_new_allocate_, load_error_) ||
            !LoadSymbol(gst_handle_, "gst_buffer_fill", gst_buffer_fill_, load_error_) ||
            !LoadSymbol(gst_handle_, "gst_mini_object_unref", gst_mini_object_unref_, load_error_) ||
            !LoadSymbol(gst_handle_, "gst_object_unref", gst_object_unref_, load_error_) ||
            !LoadSymbol(gst_app_handle_, "gst_app_src_push_buffer", gst_app_src_push_buffer_, load_error_) ||
            !LoadSymbol(gst_app_handle_, "gst_app_src_end_of_stream", gst_app_src_end_of_stream_, load_error_))
        {
            load_failed_ = true;
            error = load_error_;
            return false;
        }

        loaded_ = true;
        return true;
    }

    std::mutex mutex_;
    bool loaded_ = false;
    bool initialized_ = false;
    bool load_failed_ = false;
    std::string load_error_;
    void* glib_handle_ = nullptr;
    void* gst_handle_ = nullptr;
    void* gst_app_handle_ = nullptr;
    GErrorFreeFn g_error_free_ = nullptr;
    GstInitCheckFn gst_init_check_ = nullptr;
    GstDeinitFn gst_deinit_ = nullptr;
    GstParseLaunchFn gst_parse_launch_ = nullptr;
    GstBinGetByNameFn gst_bin_get_by_name_ = nullptr;
    GstElementSetStateFn gst_element_set_state_ = nullptr;
    GstBufferNewAllocateFn gst_buffer_new_allocate_ = nullptr;
    GstBufferFillFn gst_buffer_fill_ = nullptr;
    GstMiniObjectUnrefFn gst_mini_object_unref_ = nullptr;
    GstAppSrcPushBufferFn gst_app_src_push_buffer_ = nullptr;
    GstAppSrcEndOfStreamFn gst_app_src_end_of_stream_ = nullptr;
    GstObjectUnrefFn gst_object_unref_ = nullptr;
};

std::string BuildSinkProperties(const std::string& sink_name)
{
    std::ostringstream os;
    os << " sync=false";
    if (sink_name == "glimagesink" || sink_name == "xvimagesink" || sink_name == "ximagesink")
    {
        os << " force-aspect-ratio=false"
           << " show-preroll-frame=false"
           << " enable-last-sample=false"
           << " qos=true"
           << " max-lateness=0";
        if (sink_name != "glimagesink")
        {
            os << " processing-deadline=0";
        }
    }
    return os.str();
}

std::string BuildPipelineDescription(uint32_t width,
                                     uint32_t height,
                                     const std::string& caps_format,
                                     const std::string& sink_name)
{
    (void)width;
    (void)height;
    std::ostringstream os;
    os << "appsrc name=src is-live=true do-timestamp=true block=true format=time "
       << "caps=\"video/x-raw,format=(string)" << caps_format
       << ",width=(int)" << width
       << ",height=(int)" << height
       << "\" ! queue leaky=downstream max-size-buffers=2 max-size-bytes=0 max-size-time=0 ! "
       << "videoconvert n-threads=2 ! "
       << "queue leaky=downstream max-size-buffers=2 max-size-bytes=0 max-size-time=0 ! ";
    os << sink_name << BuildSinkProperties(sink_name);
    return os.str();
}

class DisplayProcess
{
public:
    ~DisplayProcess()
    {
        Stop();
    }

    bool Start(uint32_t width,
               uint32_t height,
               const std::string& caps_format,
               const std::vector<std::string>& sink_candidates,
               std::string& error)
    {
        Stop();

        GStreamerApi& api = GStreamerApi::Instance();
        if (!api.EnsureInitialized(error))
        {
            return false;
        }

        for (const std::string& sink : sink_candidates)
        {
            if (StartWithSink(api, width, height, caps_format, sink, error))
            {
                active_sink_ = sink;
                return true;
            }
        }
        return false;
    }

    bool WriteFrame(const uint8_t* data, size_t size, std::string& error)
    {
        if (!appsrc_)
        {
            error = "display pipeline is not running";
            return false;
        }

        const GStreamerApi& api = GStreamerApi::Instance();
        GstBuffer* buffer = api.BufferNewAllocate(size);
        if (!buffer)
        {
            error = "failed to allocate GStreamer buffer";
            return false;
        }

        if (api.BufferFill(buffer, data, size) != size)
        {
            api.BufferUnref(buffer);
            error = "failed to copy frame into GStreamer buffer";
            return false;
        }

        const GstFlowReturn rc = api.AppSrcPushBuffer(reinterpret_cast<GstAppSrc*>(appsrc_), buffer);
        if (rc < GST_FLOW_OK)
        {
            std::ostringstream os;
            os << "appsrc push failed: " << rc;
            error = os.str();
            return false;
        }

        return true;
    }

    void Stop()
    {
        if (appsrc_)
        {
            const GStreamerApi& api = GStreamerApi::Instance();
            api.AppSrcEndOfStream(reinterpret_cast<GstAppSrc*>(appsrc_));
            api.ObjectUnref(appsrc_);
            appsrc_ = nullptr;
        }

        if (pipeline_)
        {
            const GStreamerApi& api = GStreamerApi::Instance();
            api.ElementSetState(pipeline_, GST_STATE_NULL);
            api.ObjectUnref(pipeline_);
            pipeline_ = nullptr;
        }

        active_sink_.clear();
    }

    const std::string& ActiveSink() const
    {
        return active_sink_;
    }

private:
    bool StartWithSink(GStreamerApi& api,
                       uint32_t width,
                       uint32_t height,
                       const std::string& caps_format,
                       const std::string& sink_name,
                       std::string& error)
    {
        const std::string pipeline_description =
            BuildPipelineDescription(width, height, caps_format, sink_name);

        GstElement* pipeline = api.ParseLaunch(pipeline_description, error);
        if (!pipeline)
        {
            return false;
        }

        GstElement* appsrc = api.BinGetByName(pipeline, "src");
        if (!appsrc)
        {
            api.ObjectUnref(pipeline);
            error = "failed to locate appsrc in pipeline";
            return false;
        }

        if (api.ElementSetState(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
        {
            api.ObjectUnref(appsrc);
            api.ElementSetState(pipeline, GST_STATE_NULL);
            api.ObjectUnref(pipeline);
            std::ostringstream os;
            os << "failed to start sink '" << sink_name << "'";
            error = os.str();
            return false;
        }

        pipeline_ = pipeline;
        appsrc_ = appsrc;
        return true;
    }

    GstElement* pipeline_ = nullptr;
    GstElement* appsrc_ = nullptr;
    std::string active_sink_;
};

struct FrameSlot
{
    CGrabResultPtr result;
    std::vector<uint8_t> bytes;
    CPylonImage image;
};

struct WorkerSnapshot
{
    uint64_t grabbed = 0;
    uint64_t displayed = 0;
    uint64_t skipped = 0;
    uint64_t write_errors = 0;
    uint64_t max_host_gap_us = 0;
    uint64_t max_cam_gap_us = 0;
    std::string label;
    std::string pixel_format;
    std::string output_format;
    std::string sink;
};

class CameraWorker
{
public:
    CameraWorker(size_t index, IPylonDevice* device, const Options& options, CameraTopology topology)
        : index_(index)
        , camera_(device)
        , options_(options)
        , topology_(std::move(topology))
    {
        label_ = "cam" + std::to_string(index_);
    }

    ~CameraWorker()
    {
        Stop();
    }

    void Prepare()
    {
        Configure();
    }

    void Start()
    {
        if (!camera_.IsOpen())
        {
            Configure();
        }
        stopping_ = false;
        display_thread_ = std::thread(&CameraWorker::DisplayLoop, this);
        camera_.StartGrabbing(GrabStrategy_LatestImageOnly, GrabLoop_ProvidedByUser);
        capture_thread_ = std::thread(&CameraWorker::CaptureLoop, this);
    }

    void Stop()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        display_cv_.notify_all();

        if (camera_.IsGrabbing())
        {
            camera_.StopGrabbing();
        }

        if (capture_thread_.joinable())
        {
            capture_thread_.join();
        }
        if (display_thread_.joinable())
        {
            display_thread_.join();
        }

        display_.Stop();

        if (camera_.IsOpen())
        {
            camera_.Close();
        }

        // Reset internal state so a subsequent Start() reconfigures display
        // and gap tracking from scratch.
        display_started_ = false;
        sink_in_use_.clear();
        ready_seq_ = 0;
        next_seq_ = 0;
        ready_index_ = kNoSlot;
        display_index_ = kNoSlot;
        prev_host_time_valid_ = false;
        prev_cam_ts_valid_ = false;
        max_host_gap_us_.store(0, std::memory_order_relaxed);
        max_cam_gap_us_.store(0, std::memory_order_relaxed);
        notes_.clear();
    }

    WorkerSnapshot Snapshot()
    {
        WorkerSnapshot snapshot;
        snapshot.grabbed = grabbed_.load();
        snapshot.displayed = displayed_.load();
        snapshot.skipped = skipped_.load();
        snapshot.write_errors = write_errors_.load();
        snapshot.max_host_gap_us = max_host_gap_us_.exchange(0, std::memory_order_relaxed);
        snapshot.max_cam_gap_us = max_cam_gap_us_.exchange(0, std::memory_order_relaxed);
        snapshot.label = label_;
        snapshot.pixel_format = current_pixel_format_;
        snapshot.output_format = output_format_.description;
        snapshot.sink = sink_in_use_;
        return snapshot;
    }

    bool HasFailed() const
    {
        return failed_.load();
    }

    std::string FailureMessage() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return failure_message_;
    }

    void PrintConfiguration() const
    {
        std::cout << label_ << ": " << model_ << " serial=" << serial_;
        if (!current_pixel_format_.empty())
        {
            std::cout << " camera_pixel_format=" << current_pixel_format_;
        }
        std::cout << '\n';
        if (topology_.detected)
        {
            std::cout << "  USB=" << topology_.sysfs_name
                      << " bus=" << topology_.bus
                      << " controller=" << topology_.controller
                      << " cameras_on_controller=" << topology_.controller_camera_count
                      << '\n';
        }
        for (const std::string& note : notes_)
        {
            std::cout << "  " << note << '\n';
        }
    }

private:
    int64_t SelectThroughputLimit(int64_t payload_bytes) const
    {
        (void)payload_bytes;
        if (options_.throughput_limit_force_off)
        {
            return 0;
        }
        if (options_.throughput_limit > 0)
        {
            return options_.throughput_limit;
        }
        if (options_.throughput_budget > 0)
        {
            return std::max<int64_t>(1, options_.throughput_budget / static_cast<int64_t>(options_.camera_count));
        }
        return 0;
    }

    double SelectAcquisitionFrameRate(int64_t payload_bytes, std::string& reason) const
    {
        if (options_.target_fps > 0.0)
        {
            reason = "target";
            return options_.target_fps;
        }

        if (payload_bytes <= 0 || options_.shared_usb_controller_budget <= 0 || topology_.controller_camera_count <= 1)
        {
            return 0.0;
        }

        const double per_camera_budget =
            static_cast<double>(options_.shared_usb_controller_budget) /
            static_cast<double>(topology_.controller_camera_count);
        reason = "auto_usb";
        return per_camera_budget / static_cast<double>(payload_bytes);
    }

    void Configure()
    {
        model_ = camera_.GetDeviceInfo().GetModelName();
        serial_ = camera_.GetDeviceInfo().GetSerialNumber();
        size_t buffers = options_.max_num_buffer;
        if (options_.camera_count >= 2 && buffers < 16)
        {
            buffers = 16;
            notes_.push_back("MaxNumBuffer(auto)=16");
        }
        camera_.MaxNumBuffer = buffers;
        camera_.OutputQueueSize = 1;
        camera_.Open();
        CAcquireContinuousConfiguration().OnOpened(camera_);

        INodeMap& node_map = camera_.GetNodeMap();
        INodeMap& stream_map = camera_.GetStreamGrabberNodeMap();

        int64_t transfer_size = options_.max_transfer_size;
        if (transfer_size <= 0 && options_.camera_count >= 3)
        {
            transfer_size = 262144;
            notes_.push_back("MaxTransferSize(auto)=262144");
        }
        if (transfer_size > 0)
        {
            OverrideIntegerNode(stream_map, "MaxTransferSize", transfer_size, notes_);
        }
        int64_t queued_urbs = options_.num_max_queued_urbs;
        if (queued_urbs <= 0 && options_.camera_count >= 3)
        {
            queued_urbs = 16;
            const int64_t usbfs_memory_mb = ReadUsbfsMemoryMb();
            if (usbfs_memory_mb > 0 && transfer_size > 0)
            {
                const int64_t usbfs_bytes = usbfs_memory_mb * 1024 * 1024;
                const int64_t per_camera_bytes =
                    (usbfs_bytes * 3) / (4 * static_cast<int64_t>(options_.camera_count));
                queued_urbs = std::clamp<int64_t>(per_camera_bytes / transfer_size, 8, 64);
            }
            notes_.push_back("NumMaxQueuedUrbs(auto_usbfs)=" + std::to_string(queued_urbs));
        }
        if (queued_urbs > 0)
        {
            OverrideIntegerNode(stream_map, "NumMaxQueuedUrbs", queued_urbs, notes_);
        }

        if (const auto value = ReadIntegerNode(stream_map, "MaxTransferSize"))
        {
            notes_.push_back("MaxTransferSize(current)=" + std::to_string(*value));
        }
        if (const auto value = ReadIntegerNode(stream_map, "NumMaxQueuedUrbs"))
        {
            notes_.push_back("NumMaxQueuedUrbs(current)=" + std::to_string(*value));
        }

        // Keep frame cadence stable by disabling camera-side auto loops when available.
        OverrideEnumNode(node_map, "ExposureAuto", "Off", notes_);
        OverrideEnumNode(node_map, "GainAuto", "Off", notes_);
        OverrideEnumNode(node_map, "BalanceWhiteAuto", "Off", notes_);

        CEnumParameter pixel_format(node_map, "PixelFormat");
        if (pixel_format.IsValid() && IsWritable(pixel_format.GetNode()))
        {
            bool configured = false;
            if (!options_.forced_pixel_format.empty())
            {
                configured = TrySetEnumValue(pixel_format, options_.forced_pixel_format);
                if (!configured)
                {
                    throw std::runtime_error(label_ + ": unable to set PixelFormat=" + options_.forced_pixel_format);
                }
            }
            else
            {
                static const std::array<const char*, 10> kPreferredFormats{
                    "BayerRG8",
                    "BayerGR8",
                    "BayerGB8",
                    "BayerBG8",
                    "YCbCr422_8",
                    "RGB8",
                    "RGB8Packed",
                    "BGR8",
                    "BGR8Packed",
                    "Mono8",
                };
                for (const char* candidate : kPreferredFormats)
                {
                    if (TrySetEnumValue(pixel_format, candidate))
                    {
                        configured = true;
                        break;
                    }
                }
            }

            current_pixel_format_ = pixel_format.ToString().c_str();
            if (configured)
            {
                notes_.push_back("PixelFormat(selected)=" + current_pixel_format_);
            }
        }

        const int64_t payload_for_limit = ReadIntegerNode(node_map, "PayloadSize").value_or(0);
        std::string frame_rate_reason;
        const double acquisition_frame_rate = SelectAcquisitionFrameRate(payload_for_limit, frame_rate_reason);
        try
        {
            CBooleanParameter enable(node_map, "AcquisitionFrameRateEnable");
            if (enable.IsValid() && IsWritable(enable.GetNode()))
            {
                const bool wanted = acquisition_frame_rate > 0.0;
                enable.SetValue(wanted);
                notes_.push_back(std::string("AcquisitionFrameRateEnable=") + (wanted ? "true" : "false"));
            }
        }
        catch (const GenericException&)
        {
        }
        if (acquisition_frame_rate > 0.0)
        {
            try
            {
                CFloatParameter rate(node_map, "AcquisitionFrameRate");
                if (rate.IsValid() && IsWritable(rate.GetNode()))
                {
                    rate.TrySetValue(acquisition_frame_rate, FloatValueCorrection_ClipToRange);
                    std::ostringstream os;
                    os << "AcquisitionFrameRate(" << frame_rate_reason << ")=" << rate.GetValue();
                    notes_.push_back(os.str());
                }
            }
            catch (const GenericException&)
            {
            }
        }

        const int64_t throughput_limit = SelectThroughputLimit(payload_for_limit);

        if (throughput_limit > 0)
        {
            OverrideEnumNode(node_map, "DeviceLinkThroughputLimitMode", "On", notes_);
            OverrideIntegerNode(node_map, "DeviceLinkThroughputLimit", throughput_limit, notes_);
            if (options_.throughput_budget > 0)
            {
                notes_.push_back("ThroughputBudget(total)=" + std::to_string(options_.throughput_budget));
                notes_.push_back("ThroughputBudget(per_camera)=" + std::to_string(throughput_limit));
            }
        }
        else
        {
            if (OverrideEnumNode(node_map, "DeviceLinkThroughputLimitMode", "Off", notes_))
            {
                notes_.push_back("ThroughputLimit(disabled)");
                if (options_.throughput_limit == 0 && options_.throughput_budget == 0)
                {
                    notes_.push_back("ThroughputLimit(auto_policy)=disabled; AcquisitionFrameRate is the primary throttle");
                }
            }
            else
            {
                notes_.push_back("ThroughputLimit(disable not supported)");
            }
        }

        if (const auto value = ReadEnumNode(node_map, "DeviceLinkThroughputLimitMode"))
        {
            notes_.push_back("DeviceLinkThroughputLimitMode(current)=" + *value);
        }
        if (const auto value = ReadIntegerNode(node_map, "DeviceLinkThroughputLimit"))
        {
            notes_.push_back("DeviceLinkThroughputLimit(current)=" + std::to_string(*value));
        }

        if (const auto value = ReadFloatNode(node_map, "ResultingFrameRate"))
        {
            std::ostringstream os;
            os << "ResultingFrameRate(current)=" << *value;
            notes_.push_back(os.str());
        }
        if (const auto value = ReadFloatNode(node_map, "ExposureTime"))
        {
            std::ostringstream os;
            os << "ExposureTime(current_us)=" << *value;
            notes_.push_back(os.str());
        }
        if (const auto value = ReadIntegerNode(node_map, "PayloadSize"))
        {
            notes_.push_back("PayloadSize(current_bytes)=" + std::to_string(*value));
        }
        if (const auto value = ReadIntegerNode(node_map, "DeviceLinkCurrentThroughput"))
        {
            notes_.push_back("DeviceLinkCurrentThroughput(current_Bps)=" + std::to_string(*value));
        }
        if (const auto value = ReadIntegerNode(node_map, "BslDeviceLinkCurrentThroughput"))
        {
            notes_.push_back("BslDeviceLinkCurrentThroughput(current_Bps)=" + std::to_string(*value));
        }

        // Estimate host-side conversion write bandwidth for display path diagnostics.
        if (const auto payload = ReadIntegerNode(node_map, "PayloadSize"))
        {
            int64_t estimated_display_bytes = 0;
            if (const auto width = ReadIntegerNode(node_map, "Width"))
            {
                if (const auto height = ReadIntegerNode(node_map, "Height"))
                {
                    estimated_display_bytes = (*width) * (*height) * 3;
                    notes_.push_back("DisplayBytesPerFrame(estimated)=" + std::to_string(estimated_display_bytes));
                }
            }
            if (estimated_display_bytes > 0)
            {
                if (const auto fps = ReadFloatNode(node_map, "ResultingFrameRate"))
                {
                    const double input_bw = (*payload) * (*fps);
                    const double output_bw = static_cast<double>(estimated_display_bytes) * (*fps);
                    std::ostringstream os;
                    os << "HostBandwidthEstimate(in_Bps/out_Bps)="
                       << static_cast<int64_t>(input_bw) << '/'
                       << static_cast<int64_t>(output_bw);
                    notes_.push_back(os.str());
                }
            }
        }
    }

    void CaptureLoop()
    {
        try
        {
            while (!g_stop_requested.load() && camera_.IsGrabbing())
            {
                CGrabResultPtr result;
                if (!camera_.RetrieveResult(1000, result, TimeoutHandling_Return))
                {
                    continue;
                }

                if (!result)
                {
                    continue;
                }

                if (!result->GrabSucceeded())
                {
                    continue;
                }

                grabbed_.fetch_add(1);
                skipped_.fetch_add(result->GetNumberOfSkippedImages());

                {
                    const auto now = std::chrono::steady_clock::now();
                    if (prev_host_time_valid_)
                    {
                        const uint64_t host_gap_us = static_cast<uint64_t>(
                            std::chrono::duration_cast<std::chrono::microseconds>(now - prev_host_time_).count());
                        uint64_t prev_max = max_host_gap_us_.load(std::memory_order_relaxed);
                        while (host_gap_us > prev_max &&
                               !max_host_gap_us_.compare_exchange_weak(prev_max, host_gap_us,
                                                                       std::memory_order_relaxed))
                        {
                        }
                    }
                    prev_host_time_ = now;
                    prev_host_time_valid_ = true;

                    const uint64_t cam_ts_ns = result->GetTimeStamp();
                    if (prev_cam_ts_valid_ && cam_ts_ns >= prev_cam_ts_)
                    {
                        const uint64_t cam_gap_us = (cam_ts_ns - prev_cam_ts_) / 1000ULL;
                        uint64_t prev_max = max_cam_gap_us_.load(std::memory_order_relaxed);
                        while (cam_gap_us > prev_max &&
                               !max_cam_gap_us_.compare_exchange_weak(prev_max, cam_gap_us,
                                                                      std::memory_order_relaxed))
                        {
                        }
                    }
                    prev_cam_ts_ = cam_ts_ns;
                    prev_cam_ts_valid_ = true;
                }

                const OutputFormat format = SelectOutputFormat(result->GetPixelType());
                const bool needs_reset =
                    !display_started_ ||
                    width_ != result->GetWidth() ||
                    height_ != result->GetHeight() ||
                    format.mode != output_format_.mode ||
                    format.pixel_type != output_format_.pixel_type;

                if (needs_reset)
                {
                    ReconfigureDisplay(result, format);
                }

                const size_t slot_index = AcquireWritableSlot();
                FrameSlot& slot = slots_[slot_index];
                slot.result = result;
                ConvertHeldResult(slot, frame_bytes_);
                slot.result.Release();

                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    ready_index_ = slot_index;
                    ready_seq_ = ++next_seq_;
                }
                display_cv_.notify_one();
            }
        }
        catch (const GenericException& e)
        {
            Fail(label_ + ": " + std::string(e.GetDescription()));
        }
        catch (const std::exception& e)
        {
            Fail(e.what());
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        display_cv_.notify_all();
    }

    void DisplayLoop()
    {
        uint64_t consumed_seq = 0;

        while (true)
        {
            size_t slot_index = kNoSlot;
            size_t frame_bytes = 0;

            {
                std::unique_lock<std::mutex> lock(mutex_);
                display_cv_.wait(lock, [&] {
                    return stopping_ || ready_seq_ > consumed_seq;
                });

                if (stopping_ && ready_seq_ <= consumed_seq)
                {
                    break;
                }

                slot_index = ready_index_;
                display_index_ = slot_index;
                consumed_seq = ready_seq_;
                frame_bytes = frame_bytes_;
            }

            std::string error;
            FrameSlot& slot = slots_[slot_index];
            if (!display_.WriteFrame(slot.bytes.data(), frame_bytes, error))
            {
                write_errors_.fetch_add(1);
                Fail(label_ + ": " + error);
                break;
            }

            displayed_.fetch_add(1);

            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (display_index_ == slot_index)
                {
                    display_index_ = kNoSlot;
                }
            }
        }
    }

    void ReconfigureDisplay(const CGrabResultPtr& result, const OutputFormat& format)
    {
        display_.Stop();
        output_format_ = format;
        width_ = result->GetWidth();
        height_ = result->GetHeight();
        frame_bytes_ = width_ * height_ * format.bytes_per_pixel;

        if (frame_bytes_ == 0)
        {
            throw std::runtime_error(label_ + ": invalid frame geometry");
        }

        for (FrameSlot& slot : slots_)
        {
            slot.result.Release();
            slot.image.Release();
            slot.bytes.assign(frame_bytes_, 0);
            if (format.mode == CopyMode::ConvertToBgr)
            {
                slot.image.AttachUserBuffer(
                    slot.bytes.data(),
                    slot.bytes.size(),
                    format.pixel_type,
                    width_,
                    height_,
                    0,
                    ImageOrientation_TopDown,
                    nullptr);
            }
        }

        converter_.OutputPixelFormat = format.pixel_type;
        converter_.OutputPaddingX = 0;

        std::string error;
        if (!display_.Start(width_, height_, format.caps_format, options_.sink_candidates, error))
        {
            throw std::runtime_error(label_ + ": " + error);
        }

        sink_in_use_ = display_.ActiveSink();
        notes_.push_back("Display=" + std::to_string(width_) + "x" + std::to_string(height_) +
                         " via " + sink_in_use_ + " (" + format.description + ")");
        display_started_ = true;
    }

    size_t AcquireWritableSlot()
    {
        size_t display_index = kNoSlot;
        size_t ready_index = kNoSlot;

        {
            std::lock_guard<std::mutex> lock(mutex_);
            display_index = display_index_;
            ready_index = ready_index_;
        }

        for (size_t i = 0; i < slots_.size(); ++i)
        {
            if (i != display_index && i != ready_index)
            {
                return i;
            }
        }

        for (size_t i = 0; i < slots_.size(); ++i)
        {
            if (i != display_index)
            {
                return i;
            }
        }

        throw std::runtime_error(label_ + ": no writable frame slot available");
    }

    void ConvertHeldResult(FrameSlot& slot, size_t frame_bytes)
    {
        const CGrabResultPtr& result = slot.result;
        if (!result)
        {
            return;
        }

        if (output_format_.mode == CopyMode::ConvertToBgr)
        {
            converter_.Convert(slot.image,
                               result->GetBuffer(),
                               result->GetBufferSize(),
                               result->GetPixelType(),
                               result->GetWidth(),
                               result->GetHeight(),
                               result->GetPaddingX(),
                               ImageOrientation_TopDown);
            return;
        }

        const uint8_t* src = static_cast<const uint8_t*>(result->GetBuffer());
        uint8_t* dst = slot.bytes.data();
        const size_t row_bytes = width_ * output_format_.bytes_per_pixel;
        const size_t src_stride = row_bytes + result->GetPaddingX();

        if (result->GetPaddingX() == 0 && result->GetImageSize() == frame_bytes)
        {
            std::memcpy(dst, src, frame_bytes);
            return;
        }

        for (uint32_t y = 0; y < height_; ++y)
        {
            std::memcpy(dst + static_cast<size_t>(y) * row_bytes,
                        src + static_cast<size_t>(y) * src_stride,
                        row_bytes);
        }
    }

    void Fail(const std::string& message)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!failure_message_.empty())
            {
                return;
            }
            failure_message_ = message;
            stopping_ = true;
        }

        failed_.store(true);
        g_stop_requested.store(true);
        display_cv_.notify_all();
    }

    size_t index_;
    CInstantCamera camera_;
    const Options& options_;
    CameraTopology topology_;

    std::string label_;
    std::string model_;
    std::string serial_;
    std::string current_pixel_format_;
    std::string sink_in_use_;
    std::vector<std::string> notes_;

    std::thread capture_thread_;
    std::thread display_thread_;
    DisplayProcess display_;

    mutable std::mutex mutex_;
    std::condition_variable display_cv_;
    bool stopping_ = false;
    bool display_started_ = false;
    size_t ready_index_ = kNoSlot;
    size_t display_index_ = kNoSlot;
    uint64_t ready_seq_ = 0;
    uint64_t next_seq_ = 0;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    size_t frame_bytes_ = 0;

    OutputFormat output_format_;
    CImageFormatConverter converter_;
    std::array<FrameSlot, 3> slots_;

    std::atomic<uint64_t> grabbed_{0};
    std::atomic<uint64_t> displayed_{0};
    std::atomic<uint64_t> skipped_{0};
    std::atomic<uint64_t> write_errors_{0};
    std::atomic<uint64_t> max_host_gap_us_{0};
    std::atomic<uint64_t> max_cam_gap_us_{0};
    std::chrono::steady_clock::time_point prev_host_time_{};
    bool prev_host_time_valid_{false};
    uint64_t prev_cam_ts_{0};
    bool prev_cam_ts_valid_{false};
    std::atomic<bool> failed_{false};
    std::string failure_message_;
};

DeviceInfoList_t SelectDevices(const Options& options)
{
    CTlFactory& factory = CTlFactory::GetInstance();
    DeviceInfoList_t all_devices;
    if (factory.EnumerateDevices(all_devices) == 0)
    {
        throw std::runtime_error("No Basler cameras found");
    }

    DeviceInfoList_t selected;
    if (!options.serials.empty())
    {
        for (const std::string& wanted_serial : options.serials)
        {
            bool matched = false;
            for (const CDeviceInfo& device : all_devices)
            {
                if (std::string(device.GetSerialNumber().c_str()) == wanted_serial)
                {
                    selected.push_back(device);
                    matched = true;
                    break;
                }
            }
            if (!matched)
            {
                throw std::runtime_error("Requested serial not found: " + wanted_serial);
            }
        }
    }
    else
    {
        for (const CDeviceInfo& device : all_devices)
        {
            selected.push_back(device);
            if (selected.size() == options.camera_count)
            {
                break;
            }
        }
    }

    if (selected.size() < options.camera_count)
    {
        std::ostringstream os;
        os << "Requested " << options.camera_count << " camera(s) but only found " << selected.size();
        throw std::runtime_error(os.str());
    }

    return selected;
}

std::vector<CameraTopology> DetectCameraTopologies(const DeviceInfoList_t& devices)
{
    const auto usb_by_serial = DiscoverUsbCamerasBySerial();
    std::vector<CameraTopology> topologies(devices.size());
    std::map<std::string, size_t> controller_counts;

    for (size_t i = 0; i < devices.size(); ++i)
    {
        const std::string serial = devices[i].GetSerialNumber().c_str();
        const auto it = usb_by_serial.find(serial);
        if (it != usb_by_serial.end())
        {
            topologies[i].detected = true;
            topologies[i].sysfs_name = it->second.sysfs_name;
            topologies[i].bus = it->second.bus;
            topologies[i].controller = it->second.controller;
        }
        else
        {
            topologies[i].controller = "unknown";
        }
        ++controller_counts[topologies[i].controller];
    }

    for (CameraTopology& topology : topologies)
    {
        topology.controller_camera_count = controller_counts[topology.controller];
    }

    return topologies;
}

} // namespace

int main(int argc, char** argv)
{
    try
    {
        const Options options = ParseArgs(argc, argv);

        std::signal(SIGINT, SignalHandler);
        std::signal(SIGTERM, SignalHandler);
        std::signal(SIGPIPE, SIG_IGN);

        PylonInitialize();
        struct PylonGuard
        {
            ~PylonGuard()
            {
                PylonTerminate();
            }
        } pylon_guard;

        const DeviceInfoList_t devices = SelectDevices(options);
        const std::vector<CameraTopology> topologies = DetectCameraTopologies(devices);

        std::cout << "Using " << devices.size() << " camera(s)\n";
        std::cout << "Preferred sinks: " << Join(options.sink_candidates, ", ") << "\n\n";

        std::vector<std::unique_ptr<CameraWorker>> workers;
        workers.reserve(devices.size());

        CTlFactory& factory = CTlFactory::GetInstance();
        for (size_t i = 0; i < devices.size(); ++i)
        {
            workers.push_back(std::make_unique<CameraWorker>(i, factory.CreateDevice(devices[i]), options, topologies[i]));
            workers.back()->Prepare();
            workers.back()->PrintConfiguration();
            std::cout << '\n';
        }

        for (auto& worker : workers)
        {
            worker->Start();
        }

        std::vector<WorkerSnapshot> previous(workers.size());
        const auto start_time = std::chrono::steady_clock::now();

        while (!g_stop_requested.load())
        {
            std::this_thread::sleep_for(std::chrono::seconds(1));

            if (options.duration_seconds > 0.0)
            {
                const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time).count();
                if (elapsed >= options.duration_seconds)
                {
                    g_stop_requested.store(true);
                }
            }

            for (size_t i = 0; i < workers.size(); ++i)
            {
                WorkerSnapshot current = workers[i]->Snapshot();
                const uint64_t grab_delta = current.grabbed - previous[i].grabbed;
                const uint64_t display_delta = current.displayed - previous[i].displayed;

                std::cout << current.label
                          << " grabbed_fps=" << grab_delta
                          << " displayed_fps=" << display_delta
                          << " skipped_total=" << current.skipped
                          << " max_host_gap_ms=" << (current.max_host_gap_us / 1000)
                          << " max_cam_gap_ms=" << (current.max_cam_gap_us / 1000)
                          << " sink=" << current.sink
                          << " output=" << current.output_format
                          << '\n';

                previous[i] = current;
            }
            std::cout << std::flush;

            for (const auto& worker : workers)
            {
                if (worker->HasFailed())
                {
                    g_stop_requested.store(true);
                    break;
                }
            }
        }

        for (auto& worker : workers)
        {
            worker->Stop();
        }

        bool ok = true;
        for (const auto& worker : workers)
        {
            if (worker->HasFailed())
            {
                ok = false;
                std::cerr << worker->FailureMessage() << '\n';
            }
        }

        workers.clear();
        GStreamerApi::Instance().Deinitialize();
        PylonTerminate();
        std::cout << std::flush;
        std::cerr << std::flush;
        _exit(ok ? 0 : 1);
    }
    catch (const GenericException& e)
    {
        std::cerr << e.GetDescription() << '\n';
        return 1;
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
