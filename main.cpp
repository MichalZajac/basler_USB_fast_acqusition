#include <pylon/PylonIncludes.h>
#include <pylon/AcquireContinuousConfiguration.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <errno.h>
#include <fcntl.h>
#include <iostream>
#include <limits>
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
    int64_t throughput_limit = -1;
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
       << "  --throughput-limit BYTES  Per-camera DeviceLinkThroughputLimit override\n"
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
            options.throughput_limit = std::stoll(need_value("--throughput-limit"));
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
    std::string gst_format = "bgr";
    size_t bytes_per_pixel = 3;
    std::string description = "BGR8 (converted)";
};

OutputFormat SelectOutputFormat(EPixelType source_pixel_type)
{
    switch (source_pixel_type)
    {
    case PixelType_BGR8packed:
        return {CopyMode::DirectBgr, PixelType_BGR8packed, "bgr", 3, "BGR8 direct"};
    case PixelType_RGB8packed:
        return {CopyMode::DirectRgb, PixelType_RGB8packed, "rgb", 3, "RGB8 direct"};
    case PixelType_Mono8:
        return {CopyMode::DirectGray, PixelType_Mono8, "gray8", 1, "Mono8 direct"};
    default:
        return {};
    }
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
               size_t frame_bytes,
               const std::string& gst_format,
               const std::vector<std::string>& sink_candidates,
               std::string& error)
    {
        Stop();
        for (const std::string& sink : sink_candidates)
        {
            if (StartWithSink(width, height, frame_bytes, gst_format, sink, error))
            {
                active_sink_ = sink;
                return true;
            }
        }
        return false;
    }

    bool WriteFrame(const uint8_t* data, size_t size, std::string& error)
    {
        size_t written = 0;
        while (written < size)
        {
            const ssize_t rc = write(write_fd_, data + written, size - written);
            if (rc > 0)
            {
                written += static_cast<size_t>(rc);
                continue;
            }
            if (rc < 0 && errno == EINTR)
            {
                continue;
            }

            std::ostringstream os;
            os << "display sink write failed: " << std::strerror(errno);
            error = os.str();
            return false;
        }
        return true;
    }

    void Stop()
    {
        if (write_fd_ >= 0)
        {
            close(write_fd_);
            write_fd_ = -1;
        }

        if (pid_ > 0)
        {
            int status = 0;
            if (waitpid(pid_, &status, WNOHANG) == 0)
            {
                kill(pid_, SIGTERM);
                waitpid(pid_, &status, 0);
            }
            pid_ = -1;
        }

        active_sink_.clear();
    }

    const std::string& ActiveSink() const
    {
        return active_sink_;
    }

private:
    bool StartWithSink(uint32_t width,
                       uint32_t height,
                       size_t frame_bytes,
                       const std::string& gst_format,
                       const std::string& sink_name,
                       std::string& error)
    {
        int pipe_fds[2] = {-1, -1};
        if (pipe(pipe_fds) != 0)
        {
            std::ostringstream os;
            os << "pipe() failed: " << std::strerror(errno);
            error = os.str();
            return false;
        }

        const pid_t child = fork();
        if (child < 0)
        {
            close(pipe_fds[0]);
            close(pipe_fds[1]);
            std::ostringstream os;
            os << "fork() failed: " << std::strerror(errno);
            error = os.str();
            return false;
        }

        if (child == 0)
        {
            dup2(pipe_fds[0], STDIN_FILENO);
            close(pipe_fds[0]);
            close(pipe_fds[1]);

            std::vector<std::string> args;
            args.emplace_back("gst-launch-1.0");
            args.emplace_back("-q");
            args.emplace_back("fdsrc");
            args.emplace_back("fd=0");
            args.emplace_back(("blocksize=" + std::to_string(frame_bytes)));
            args.emplace_back("!");
            args.emplace_back("rawvideoparse");
            args.emplace_back("framerate=60/1");
            args.emplace_back("format=" + gst_format);
            args.emplace_back("width=" + std::to_string(width));
            args.emplace_back("height=" + std::to_string(height));
            args.emplace_back("!");
            args.emplace_back("videoconvert");
            args.emplace_back("n-threads=1");
            args.emplace_back("!");
            args.emplace_back(sink_name);
            args.emplace_back("sync=false");

            if (sink_name == "glimagesink" || sink_name == "xvimagesink" || sink_name == "ximagesink")
            {
                args.emplace_back("force-aspect-ratio=false");
                args.emplace_back("show-preroll-frame=false");
                args.emplace_back("enable-last-sample=false");
                args.emplace_back("qos=true");
                args.emplace_back("max-lateness=0");
                if (sink_name != "glimagesink")
                {
                    args.emplace_back("processing-deadline=0");
                }
            }

            std::vector<char*> argv;
            argv.reserve(args.size() + 1);
            for (std::string& arg : args)
            {
                argv.push_back(arg.data());
            }
            argv.push_back(nullptr);

            execvp(argv[0], argv.data());
            _exit(127);
        }

        close(pipe_fds[0]);
        write_fd_ = pipe_fds[1];
        pid_ = child;

        std::this_thread::sleep_for(std::chrono::milliseconds(200));

        int status = 0;
        if (waitpid(pid_, &status, WNOHANG) == pid_)
        {
            close(write_fd_);
            write_fd_ = -1;
            pid_ = -1;

            std::ostringstream os;
            os << "failed to start sink '" << sink_name << "'";
            error = os.str();
            return false;
        }

        return true;
    }

    int write_fd_ = -1;
    pid_t pid_ = -1;
    std::string active_sink_;
};

struct FrameSlot
{
    std::vector<uint8_t> bytes;
    CPylonImage image;
};

struct WorkerSnapshot
{
    uint64_t grabbed = 0;
    uint64_t displayed = 0;
    uint64_t skipped = 0;
    uint64_t write_errors = 0;
    std::string label;
    std::string pixel_format;
    std::string output_format;
    std::string sink;
};

class CameraWorker
{
public:
    CameraWorker(size_t index, IPylonDevice* device, const Options& options)
        : index_(index)
        , camera_(device)
        , options_(options)
    {
        label_ = "cam" + std::to_string(index_);
    }

    ~CameraWorker()
    {
        Stop();
    }

    void Start()
    {
        Configure();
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
        cv_.notify_all();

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
    }

    WorkerSnapshot Snapshot() const
    {
        WorkerSnapshot snapshot;
        snapshot.grabbed = grabbed_.load();
        snapshot.displayed = displayed_.load();
        snapshot.skipped = skipped_.load();
        snapshot.write_errors = write_errors_.load();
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
        for (const std::string& note : notes_)
        {
            std::cout << "  " << note << '\n';
        }
    }

private:
    void Configure()
    {
        model_ = camera_.GetDeviceInfo().GetModelName();
        serial_ = camera_.GetDeviceInfo().GetSerialNumber();
        camera_.MaxNumBuffer = options_.max_num_buffer;
        camera_.OutputQueueSize = 1;

        camera_.Open();
        CAcquireContinuousConfiguration().OnOpened(camera_);

        INodeMap& node_map = camera_.GetNodeMap();
        INodeMap& stream_map = camera_.GetStreamGrabberNodeMap();

        if (options_.max_transfer_size > 0)
        {
            OverrideIntegerNode(stream_map, "MaxTransferSize", options_.max_transfer_size, notes_);
        }
        if (options_.num_max_queued_urbs > 0)
        {
            OverrideIntegerNode(stream_map, "NumMaxQueuedUrbs", options_.num_max_queued_urbs, notes_);
        }

        if (const auto value = ReadIntegerNode(stream_map, "MaxTransferSize"))
        {
            notes_.push_back("MaxTransferSize(current)=" + std::to_string(*value));
        }
        if (const auto value = ReadIntegerNode(stream_map, "NumMaxQueuedUrbs"))
        {
            notes_.push_back("NumMaxQueuedUrbs(current)=" + std::to_string(*value));
        }

        const int64_t auto_throughput_limit =
            options_.throughput_limit > 0 ? options_.throughput_limit :
            (options_.camera_count > 1 ? 150000000 : -1);

        if (auto_throughput_limit > 0)
        {
            OverrideEnumNode(node_map, "DeviceLinkThroughputLimitMode", "On", notes_);
            OverrideIntegerNode(node_map, "DeviceLinkThroughputLimit", auto_throughput_limit, notes_);
        }

        if (const auto value = ReadIntegerNode(node_map, "DeviceLinkThroughputLimit"))
        {
            notes_.push_back("DeviceLinkThroughputLimit(current)=" + std::to_string(*value));
        }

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
                    "Mono8",
                    "YCbCr422_8",
                    "RGB8",
                    "RGB8Packed",
                    "BGR8",
                    "BGR8Packed",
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
                WriteSlot(result, slot_index);

                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    ready_index_ = slot_index;
                    ready_seq_ = ++next_seq_;
                }
                cv_.notify_one();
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
        cv_.notify_all();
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
                cv_.wait(lock, [&] {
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
            if (!display_.WriteFrame(slots_[slot_index].bytes.data(), frame_bytes, error))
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
        if (!display_.Start(width_, height_, frame_bytes_, format.gst_format, options_.sink_candidates, error))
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

    void WriteSlot(const CGrabResultPtr& result, size_t slot_index)
    {
        FrameSlot& slot = slots_[slot_index];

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

        if (result->GetPaddingX() == 0 && result->GetImageSize() == frame_bytes_)
        {
            std::memcpy(dst, src, frame_bytes_);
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
        cv_.notify_all();
    }

    size_t index_;
    CInstantCamera camera_;
    const Options& options_;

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
    std::condition_variable cv_;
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

        const DeviceInfoList_t devices = SelectDevices(options);

        std::cout << "Using " << devices.size() << " camera(s)\n";
        std::cout << "Preferred sinks: " << Join(options.sink_candidates, ", ") << "\n\n";

        std::vector<std::unique_ptr<CameraWorker>> workers;
        workers.reserve(devices.size());

        CTlFactory& factory = CTlFactory::GetInstance();
        for (size_t i = 0; i < devices.size(); ++i)
        {
            workers.push_back(std::make_unique<CameraWorker>(i, factory.CreateDevice(devices[i]), options));
            workers.back()->Start();
            workers.back()->PrintConfiguration();
            std::cout << '\n';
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

        PylonTerminate();
        return ok ? 0 : 1;
    }
    catch (const GenericException& e)
    {
        std::cerr << e.GetDescription() << '\n';
        PylonTerminate();
        return 1;
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        PylonTerminate();
        return 1;
    }
}
