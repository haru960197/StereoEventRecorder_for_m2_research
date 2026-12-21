#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "evt3_sync_utils.hpp"
#include "hot_pixel_mask.hpp"
#include "net_protocol.hpp"
#include "recording_config.hpp"

// Metavision HAL headers
#include <metavision/hal/device/device.h>
#include <metavision/hal/device/device_discovery.h>
#include <metavision/hal/facilities/i_camera_synchronization.h>
#include <metavision/hal/facilities/i_events_stream.h>
#include <metavision/hal/facilities/i_geometry.h>
#include <metavision/sdk/base/utils/error_utils.h>

#if __has_include(<metavision/hal/utils/device_config.h>)
#include <metavision/hal/utils/device_config.h>
#define HAS_HAL_DEVICE_CONFIG 1
#elif __has_include(<metavision/hal/device/device_config.h>)
#include <metavision/hal/device/device_config.h>
#define HAS_HAL_DEVICE_CONFIG 1
#else
#define HAS_HAL_DEVICE_CONFIG 0
#endif

#ifdef __linux__
#include <termios.h>
#include <unistd.h>
#endif

namespace {

volatile std::sig_atomic_t g_interrupted = 0;

void handle_signal(int /*sig*/)
{
  g_interrupted = 1;
}

void setup_signal_handlers()
{
  stereo_net::ignore_sigpipe();
#ifdef __linux__
  struct sigaction sa
  {
  };
  sa.sa_handler = handle_signal;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0; // Do not set SA_RESTART so blocking syscalls return on SIGINT/SIGTERM
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);
#else
  std::signal(SIGINT, handle_signal);
  std::signal(SIGTERM, handle_signal);
#endif
}

std::string trim_whitespace(const std::string &str)
{
  const auto first = std::find_if_not(str.begin(), str.end(), [](unsigned char ch) {
    return std::isspace(ch) != 0;
  });
  if (first == str.end())
  {
    return "";
  }
  const auto last = std::find_if_not(str.rbegin(), str.rend(), [](unsigned char ch) {
    return std::isspace(ch) != 0;
  }).base();
  return std::string(first, last);
}

void flush_stdin_if_tty()
{
#ifdef __linux__
  if (isatty(STDIN_FILENO))
  {
    tcflush(STDIN_FILENO, TCIFLUSH);
  }
#endif
}

enum class StatusBannerKind
{
  Success,
  Warning,
  Error,
};

bool should_use_color(bool is_stderr)
{
#ifdef __linux__
  if (isatty(is_stderr ? STDERR_FILENO : STDOUT_FILENO) == 0)
  {
    return false;
  }
  const char *no_color = std::getenv("NO_COLOR");
  if (no_color != nullptr && no_color[0] != '\0')
  {
    return false;
  }
  const char *term = std::getenv("TERM");
  if (term != nullptr && std::strcmp(term, "dumb") == 0)
  {
    return false;
  }
  return true;
#else
  (void)is_stderr;
  return false;
#endif
}

std::string truncate_for_display(const std::string &text, size_t max_len = 40)
{
  if (text.size() <= max_len)
  {
    return text;
  }
  if (max_len <= 3)
  {
    return text.substr(0, max_len);
  }
  return text.substr(0, max_len - 3) + "...";
}

void print_status_banner(std::ostream &os,
                         bool is_stderr,
                         StatusBannerKind kind,
                         const std::vector<std::string> &lines)
{
  static constexpr const char *kCircleIcon[5] = {
      "  #####  ",
      " ##   ## ",
      " ##   ## ",
      " ##   ## ",
      "  #####  ",
  };
  static constexpr const char *kCrossIcon[5] = {
      " ##   ## ",
      "  ## ##  ",
      "   ###   ",
      "  ## ##  ",
      " ##   ## ",
  };
  static constexpr const char *kDivider =
      "==============================";

  const char *const *icon = (kind == StatusBannerKind::Success) ? kCircleIcon : kCrossIcon;

  const char *color = "";
  const char *reset = "";
  if (should_use_color(is_stderr))
  {
    switch (kind)
    {
    case StatusBannerKind::Success:
      color = "\033[1;32m";
      break;
    case StatusBannerKind::Warning:
      color = "\033[1;33m";
      break;
    case StatusBannerKind::Error:
      color = "\033[1;31m";
      break;
    }
    reset = "\033[0m";
  }

  os << "\n\n"
     << color << kDivider << reset << '\n';
  for (size_t i = 0; i < 5; ++i)
  {
    os << color << icon[i] << reset;
    if (i < lines.size() && !lines[i].empty())
    {
      os << "   " << color << lines[i] << reset;
    }
    os << '\n';
  }
  os << color << kDivider << reset << std::endl;
}

void print_trial_header(long long trial_number, long long total_trials)
{
  const bool use_color = should_use_color(false);
  const char *green = use_color ? "\033[1;32m" : "";
  const char *reset = use_color ? "\033[0m" : "";

  if (total_trials > 0)
  {
    const std::string current_str = std::to_string(trial_number);
    const std::string total_str = std::to_string(total_trials);
    const size_t pad = (current_str.size() < total_str.size()) ? (total_str.size() - current_str.size()) : 0;
    std::cout << "\n==== " << std::string(pad, ' ') << green << current_str << "/" << total_str << reset << " ====\n";
  }
  else
  {
    std::cout << "\n==== " << green << trial_number << reset << " ====\n";
  }
}

void print_finish_banner()
{
  const bool use_color = should_use_color(false);
  const char *yellow = use_color ? "\033[1;33m" : "";
  const char *reset = use_color ? "\033[0m" : "";

  std::cout << "\n" << yellow << "==== FINISH ====" << reset << std::endl;
}

bool interruptible_sleep_ms(int total_ms)
{
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(total_ms);
  while (!g_interrupted)
  {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline)
    {
      return true;
    }
    const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    std::this_thread::sleep_for(std::chrono::milliseconds(std::min<long long>(50, std::max<long long>(1, rem))));
  }
  return false;
}

bool is_safe_remote_filename(const std::string &name)
{
  if (name.empty() || name == "." || name == "..")
  {
    return false;
  }
  for (char ch : name)
  {
    if (ch == '/' || ch == '\\' || ch == '\0' || ch == '\t' || ch == '\r' || ch == '\n')
    {
      return false;
    }
  }
  return true;
}

bool prepare_output_dir(const std::filesystem::path &output_dir)
{
  std::error_code dir_ec;
  if (!std::filesystem::exists(output_dir, dir_ec))
  {
    if (dir_ec || !std::filesystem::create_directories(output_dir, dir_ec))
    {
      std::cerr << "[ERROR] Failed to create output directory: " << output_dir
                << (dir_ec ? " (" + dir_ec.message() + ")" : "") << std::endl;
      return false;
    }
    std::cout << "[INFO] Created output directory: " << output_dir << std::endl;
  }
  else if (!std::filesystem::is_directory(output_dir, dir_ec))
  {
    std::cerr << "[ERROR] Output path exists and is not a directory: " << output_dir << std::endl;
    return false;
  }
  return true;
}

struct ProgramOptions
{
  bool master_mode = false;
  bool slave_mode = false;
  std::string slave_host;
  std::string bind_addr = "0.0.0.0";
  uint16_t port = 5000;
  bool port_explicit = false;

  float recording_duration = 2.5f;
  float warmup_sec = 5.0f;
  int lead_ms = 200;

  std::filesystem::path output_dir = ".";
  std::string recording_config_arg;
  std::string serial;
  std::string hot_pixels_path;
  std::string subdev_path;
  bool no_mask = false;
};

void print_usage(const char *prog)
{
  std::cout << "Usage:\n"
            << "  " << prog << " --slave  [OPTIONS]\n"
            << "  " << prog << " --master --slave-host <host[:port]> [OPTIONS]\n"
            << "\n"
            << "Synchronized two-Pi continuous RAW stereo event recorder (GenX320).\n"
            << "Keeps both cameras streaming continuously over coax hardware sync,\n"
            << "applies each camera's V4L2 hot pixel mask once after startup warmup,\n"
            << "and records synchronized trials on each Enter press.\n"
            << "\n"
            << "Mode options:\n"
            << "  --master                   Run as parent (Master) controller + camera\n"
            << "  --slave                    Run as child (Slave) TCP worker + camera\n"
            << "  --slave-host <host[:port]> Slave IP/hostname (required for --master)\n"
            << "  --bind <addr>              Bind address for --slave (default: 0.0.0.0)\n"
            << "  --port <port>              TCP control port (default: 5000)\n"
            << "\n"
            << "Common options:\n"
            << "  -d, --dir <directory>      Output directory for .raw/.sync.json (default: .)\n"
            << "  -s, --serial <id>          Camera serial ID (default: first available)\n"
            << "  --hot-pixels <path>        Custom hot_pixels JSON path\n"
            << "  --no-mask                  Disable V4L2 hot pixel masking\n"
            << "  --subdev <path>            V4L2 subdevice path (e.g. /dev/v4l-subdev0)\n"
            << "  -h, --help                 Show this help message\n"
            << "\n"
            << "Master recording options:\n"
            << "  -t, --time <seconds>       Recording duration per capture (default: 2.5)\n"
            << "  -c, --config <path>        Recording config JSON (default: config/recording_config.json)\n"
            << "  --warmup <seconds>         Warmup wait before applying hot pixel mask (default: 5.0)\n"
            << "  --lead-ms <ms>             Scheduled start lead time in ms (default: 200)\n"
            << "\n"
            << "Controls while running (Master):\n"
            << "  Enter                      Record next synchronized Master/Slave trial\n"
            << "  / + Enter                  Delete previous trial on both Master and Slave and redo\n"
            << "  q + Enter / Ctrl+C         Clear masks on both sides, stop streams, and exit\n"
            << std::endl;
}

bool parse_port_str(const std::string &str, uint16_t &out_port)
{
  if (str.empty())
  {
    return false;
  }
  char *end_ptr = nullptr;
  const long val = std::strtol(str.c_str(), &end_ptr, 10);
  if (end_ptr == str.c_str() || *end_ptr != '\0' || val < 1 || val > 65535)
  {
    return false;
  }
  out_port = static_cast<uint16_t>(val);
  return true;
}

int parse_args(int argc, char *argv[], ProgramOptions &opt)
{
  for (int i = 1; i < argc; ++i)
  {
    const std::string arg = argv[i];
    if (arg == "--master")
    {
      opt.master_mode = true;
    }
    else if (arg == "--slave")
    {
      opt.slave_mode = true;
    }
    else if (arg == "--slave-host")
    {
      if (i + 1 >= argc)
      {
        std::cerr << "[ERROR] Missing value for --slave-host option." << std::endl;
        return -1;
      }
      opt.slave_host = argv[++i];
    }
    else if (arg == "--bind")
    {
      if (i + 1 >= argc)
      {
        std::cerr << "[ERROR] Missing value for --bind option." << std::endl;
        return -1;
      }
      opt.bind_addr = argv[++i];
    }
    else if (arg == "--port")
    {
      if (i + 1 >= argc)
      {
        std::cerr << "[ERROR] Missing value for --port option." << std::endl;
        return -1;
      }
      if (!parse_port_str(argv[++i], opt.port))
      {
        std::cerr << "[ERROR] Invalid port: '" << argv[i] << "'." << std::endl;
        return -1;
      }
      opt.port_explicit = true;
    }
    else if (arg == "-t" || arg == "--time")
    {
      if (i + 1 >= argc)
      {
        std::cerr << "[ERROR] Missing value for -t/--time option." << std::endl;
        return -1;
      }
      char *end_ptr = nullptr;
      opt.recording_duration = std::strtof(argv[++i], &end_ptr);
      if (end_ptr == argv[i] || *end_ptr != '\0' ||
          !std::isfinite(opt.recording_duration) || opt.recording_duration <= 0.0f)
      {
        std::cerr << "[ERROR] Invalid duration: '" << argv[i]
                  << "'. Please provide a positive number in seconds." << std::endl;
        return -1;
      }
    }
    else if (arg == "--warmup")
    {
      if (i + 1 >= argc)
      {
        std::cerr << "[ERROR] Missing value for --warmup option." << std::endl;
        return -1;
      }
      char *end_ptr = nullptr;
      opt.warmup_sec = std::strtof(argv[++i], &end_ptr);
      if (end_ptr == argv[i] || *end_ptr != '\0' ||
          !std::isfinite(opt.warmup_sec) || opt.warmup_sec < 0.0f)
      {
        std::cerr << "[ERROR] Invalid warmup seconds: '" << argv[i] << "'." << std::endl;
        return -1;
      }
    }
    else if (arg == "--lead-ms")
    {
      if (i + 1 >= argc)
      {
        std::cerr << "[ERROR] Missing value for --lead-ms option." << std::endl;
        return -1;
      }
      char *end_ptr = nullptr;
      const long val = std::strtol(argv[++i], &end_ptr, 10);
      if (end_ptr == argv[i] || *end_ptr != '\0' || val <= 0 || val > 10000)
      {
        std::cerr << "[ERROR] Invalid --lead-ms value: '" << argv[i] << "' (1..10000)." << std::endl;
        return -1;
      }
      opt.lead_ms = static_cast<int>(val);
    }
    else if (arg == "-d" || arg == "--dir")
    {
      if (i + 1 >= argc)
      {
        std::cerr << "[ERROR] Missing value for -d/--dir option." << std::endl;
        return -1;
      }
      opt.output_dir = argv[++i];
    }
    else if (arg == "-c" || arg == "--config")
    {
      if (i + 1 >= argc)
      {
        std::cerr << "[ERROR] Missing value for -c/--config option." << std::endl;
        return -1;
      }
      opt.recording_config_arg = argv[++i];
    }
    else if (arg == "-s" || arg == "--serial")
    {
      if (i + 1 >= argc)
      {
        std::cerr << "[ERROR] Missing value for -s/--serial option." << std::endl;
        return -1;
      }
      opt.serial = argv[++i];
    }
    else if (arg == "--hot-pixels")
    {
      if (i + 1 >= argc)
      {
        std::cerr << "[ERROR] Missing value for --hot-pixels option." << std::endl;
        return -1;
      }
      opt.hot_pixels_path = argv[++i];
    }
    else if (arg == "--no-mask")
    {
      opt.no_mask = true;
    }
    else if (arg == "--subdev")
    {
      if (i + 1 >= argc)
      {
        std::cerr << "[ERROR] Missing value for --subdev option." << std::endl;
        return -1;
      }
      opt.subdev_path = argv[++i];
    }
    else if (arg == "-h" || arg == "--help")
    {
      print_usage(argv[0]);
      return 0;
    }
    else if (!arg.empty() && arg[0] == '-')
    {
      std::cerr << "[ERROR] Unknown option: '" << arg << "'. Use -h for help." << std::endl;
      return -1;
    }
    else
    {
      std::cerr << "[ERROR] Unexpected positional argument: '" << arg << "'. Use -h for help." << std::endl;
      return -1;
    }
  }

  if (opt.master_mode == opt.slave_mode)
  {
    std::cerr << "[ERROR] Specify exactly one of --master or --slave. Use -h for help." << std::endl;
    return -1;
  }

  if (opt.master_mode)
  {
    if (opt.slave_host.empty())
    {
      std::cerr << "[ERROR] --master requires --slave-host <host[:port]>." << std::endl;
      return -1;
    }
    const size_t colon = opt.slave_host.rfind(':');
    if (colon != std::string::npos && opt.slave_host.find(']') == std::string::npos)
    {
      const std::string host_part = opt.slave_host.substr(0, colon);
      const std::string port_part = opt.slave_host.substr(colon + 1);
      uint16_t parsed_port = 0;
      if (host_part.empty() || !parse_port_str(port_part, parsed_port))
      {
        std::cerr << "[ERROR] Invalid --slave-host format: '" << opt.slave_host << "'." << std::endl;
        return -1;
      }
      opt.slave_host = host_part;
      if (!opt.port_explicit)
      {
        opt.port = parsed_port;
      }
    }
  }

  return 1;
}

class CameraStreamController
{
public:
  struct CaptureResult
  {
    bool ok = false;
    std::string error_msg;
    uint64_t file_size = 0;
    stereo_sync::CaptureTimestampSummary summary;
  };

  ~CameraStreamController()
  {
    stop_stream();
  }

  bool open_device(const std::string &serial, int &out_width, int &out_height, std::string &error_msg)
  {
    try
    {
#if HAS_HAL_DEVICE_CONFIG
      Metavision::DeviceConfig device_config;
      device_config.set_format("EVT3");
      device_config.enable_biases_range_check_bypass(true);
      device_ = Metavision::DeviceDiscovery::open(serial, device_config);
#else
      device_ = Metavision::DeviceDiscovery::open(serial);
#endif
    }
    catch (const std::exception &e)
    {
      error_msg = std::string("Exception during device discovery: ") + e.what();
      return false;
    }

    if (!device_)
    {
      error_msg = "Failed to open camera via Metavision HAL.";
      return false;
    }

    i_events_stream_ = device_->get_facility<Metavision::I_EventsStream>();
    i_camera_sync_ = device_->get_facility<Metavision::I_CameraSynchronization>();
    i_geometry_ = device_->get_facility<Metavision::I_Geometry>();

    if (!i_events_stream_)
    {
      error_msg = "I_EventsStream facility not available.";
      return false;
    }
    if (!i_camera_sync_)
    {
      error_msg = "I_CameraSynchronization facility not available.";
      return false;
    }

    out_width = i_geometry_ ? i_geometry_->get_width() : 320;
    out_height = i_geometry_ ? i_geometry_->get_height() : 320;
    return true;
  }

  bool start_stream(bool is_master, std::string &error_msg)
  {
    if (!device_ || !i_events_stream_ || !i_camera_sync_)
    {
      error_msg = "Camera device is not open.";
      return false;
    }

    slave_mode_ = !is_master;
    if (is_master)
    {
      if (!i_camera_sync_->set_mode_master())
      {
        error_msg = "Could not set Master mode. Synchronization might not be supported.";
        return false;
      }
      std::cout << "[INFO] Set camera synchronization mode: MASTER" << std::endl;
    }
    else
    {
      if (!i_camera_sync_->set_mode_slave())
      {
        error_msg = "Could not set Slave mode. Synchronization might not be supported.";
        return false;
      }
      std::cout << "[INFO] Set camera synchronization mode: SLAVE" << std::endl;
    }

    try
    {
      i_events_stream_->start();
    }
    catch (const std::exception &e)
    {
      error_msg = std::string("Failed to start event stream: ") + e.what();
      return false;
    }

    stop_thread_.store(false);
    stream_error_.store(false);
    stream_started_ = true;
    stream_thread_ = std::thread(&CameraStreamController::stream_loop, this);
    return true;
  }

  bool wait_for_sync(int timeout_ms, volatile std::sig_atomic_t *interrupted)
  {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!stream_error_.load())
    {
      if (interrupted && *interrupted)
      {
        return false;
      }
      if (tracker_.is_synced() && tracker_.current_ts_us() > 0)
      {
        return true;
      }
      if (std::chrono::steady_clock::now() >= deadline)
      {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
  }

  uint64_t current_ts_us() const { return tracker_.current_ts_us(); }
  uint64_t current_loop() const { return tracker_.current_loop(); }
  bool has_stream_error() const { return stream_error_.load(); }

  bool schedule_capture(const std::filesystem::path &path,
                        uint64_t t_start_us,
                        uint64_t t_end_us,
                        uint64_t expected_wait_ms,
                        uint64_t duration_ms)
  {
    std::lock_guard<std::mutex> lock(cap_mutex_);
    if (cap_state_ != CaptureState::Idle || stream_error_.load())
    {
      return false;
    }
    const auto now = std::chrono::steady_clock::now();
    req_ = CaptureRequest{};
    req_.path = path;
    req_.t_start_us = t_start_us;
    req_.t_end_us = t_end_us;
    req_.duration_ms = duration_ms;
    req_.wall_start_deadline = now + std::chrono::milliseconds(expected_wait_ms + 2000);
    req_.wall_end_deadline = req_.wall_start_deadline + std::chrono::milliseconds(duration_ms + 3000);
    req_.cancel_requested = false;
    cap_result_ = CaptureResult{};
    cap_state_ = CaptureState::Scheduled;
    return true;
  }

  CaptureResult wait_capture_done(uint64_t timeout_ms, volatile std::sig_atomic_t *interrupted)
  {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::unique_lock<std::mutex> lock(cap_mutex_);

    while (cap_state_ != CaptureState::Finished && cap_state_ != CaptureState::Idle)
    {
      if (interrupted && *interrupted)
      {
        req_.cancel_requested = true;
      }
      if (std::chrono::steady_clock::now() >= deadline)
      {
        req_.cancel_requested = true;
        cap_cv_.wait_for(lock, std::chrono::milliseconds(1000), [&]() {
          return cap_state_ == CaptureState::Finished || cap_state_ == CaptureState::Idle;
        });
        break;
      }
      cap_cv_.wait_for(lock, std::chrono::milliseconds(50));
    }

    CaptureResult res = cap_result_;
    if (cap_state_ == CaptureState::Finished)
    {
      cap_state_ = CaptureState::Idle;
    }
    else if (cap_state_ != CaptureState::Idle)
    {
      res.ok = false;
      res.error_msg = "Timed out waiting for camera capture thread.";
    }
    return res;
  }

  void stop_stream()
  {
    if (!stream_started_)
    {
      return;
    }

    {
      std::lock_guard<std::mutex> lock(cap_mutex_);
      if (cap_state_ == CaptureState::Scheduled || cap_state_ == CaptureState::Recording)
      {
        req_.cancel_requested = true;
      }
    }

    stop_thread_.store(true);
    if (stream_thread_.joinable())
    {
      stream_thread_.join();
    }

    if (i_events_stream_)
    {
      try
      {
        i_events_stream_->stop_log_raw_data();
      }
      catch (...)
      {
      }
      try
      {
        i_events_stream_->stop();
      }
      catch (...)
      {
      }
    }
    stream_started_ = false;
  }

private:
  enum class CaptureState
  {
    Idle,
    Scheduled,
    Recording,
    Finished
  };

  struct CaptureRequest
  {
    std::filesystem::path path;
    uint64_t t_start_us = 0;
    uint64_t t_end_us = 0;
    uint64_t duration_ms = 0;
    std::chrono::steady_clock::time_point wall_start_deadline;
    std::chrono::steady_clock::time_point wall_end_deadline;
    bool cancel_requested = false;
  };

  void finish_capture_locked(bool ok,
                             const std::string &err_msg,
                             const stereo_sync::CaptureTimestampSummary &summary)
  {
    CaptureResult res;
    res.summary = summary;
    std::error_code size_ec;
    res.file_size = std::filesystem::file_size(req_.path, size_ec);
    if (size_ec)
    {
      res.file_size = 0;
    }

    if (!ok)
    {
      res.ok = false;
      res.error_msg = err_msg;
    }
    else if (size_ec || res.file_size == 0)
    {
      res.ok = false;
      res.error_msg = size_ec ? "Could not verify saved RAW file size." : "Saved RAW file is 0 bytes.";
    }
    else
    {
      res.ok = true;
    }

    cap_result_ = std::move(res);
    cap_state_ = CaptureState::Finished;
    cap_cv_.notify_all();
  }

  void start_recording_locked(const std::chrono::steady_clock::time_point &now)
  {
    if (!i_events_stream_->log_raw_data(req_.path.string()))
    {
      finish_capture_locked(false,
                            "Failed to open RAW output file: " + req_.path.string(),
                            stereo_sync::CaptureTimestampSummary{});
      return;
    }
    tracker_.begin_capture_tracking();
    req_.wall_end_deadline = now + std::chrono::milliseconds(req_.duration_ms + 3000);
    cap_state_ = CaptureState::Recording;
  }

  void stop_recording_locked(bool ok, const std::string &err_msg)
  {
    i_events_stream_->stop_log_raw_data();
    const auto summary = tracker_.end_capture_tracking();
    finish_capture_locked(ok, err_msg, summary);
  }

  void stream_loop()
  {
    while (!stop_thread_.load())
    {
      const short status = i_events_stream_->poll_buffer();
      const auto now = std::chrono::steady_clock::now();

      if (status < 0)
      {
        std::cerr << "\n[WARN] Event stream ended unexpectedly (poll returned " << status << ")." << std::endl;
        stream_error_.store(true);
        std::lock_guard<std::mutex> lock(cap_mutex_);
        if (cap_state_ == CaptureState::Recording)
        {
          stop_recording_locked(false, "Event stream ended unexpectedly during recording.");
        }
        else if (cap_state_ == CaptureState::Scheduled)
        {
          finish_capture_locked(false, "Event stream ended unexpectedly before capture started.", {});
        }
        break;
      }

      if (status > 0)
      {
        {
          std::lock_guard<std::mutex> lock(cap_mutex_);
          if (cap_state_ == CaptureState::Scheduled)
          {
            if (req_.cancel_requested)
            {
              finish_capture_locked(false, "Capture cancelled before start.", {});
            }
            else if (tracker_.current_ts_us() >= req_.t_start_us || now >= req_.wall_start_deadline)
            {
              start_recording_locked(now);
            }
          }
        }

        // Drain buffer (writes to RAW file when log_raw_data() is active)
        auto buf = i_events_stream_->get_latest_raw_data();
        if (buf && buf.size() > 0)
        {
          tracker_.feed(buf.data(), buf.size(), slave_mode_);
        }

        {
          std::lock_guard<std::mutex> lock(cap_mutex_);
          if (cap_state_ == CaptureState::Scheduled)
          {
            if (req_.cancel_requested)
            {
              finish_capture_locked(false, "Capture cancelled before start.", {});
            }
            else if (tracker_.current_ts_us() >= req_.t_start_us || now >= req_.wall_start_deadline)
            {
              start_recording_locked(now);
            }
          }
          else if (cap_state_ == CaptureState::Recording)
          {
            if (req_.cancel_requested)
            {
              stop_recording_locked(false, "Capture interrupted.");
            }
            else if (tracker_.current_ts_us() >= req_.t_end_us || now >= req_.wall_end_deadline)
            {
              stop_recording_locked(true, "");
            }
          }
        }
      }
      else
      {
        {
          std::lock_guard<std::mutex> lock(cap_mutex_);
          if (cap_state_ == CaptureState::Scheduled)
          {
            if (req_.cancel_requested)
            {
              finish_capture_locked(false, "Capture cancelled before start.", {});
            }
            else if (now >= req_.wall_start_deadline)
            {
              start_recording_locked(now);
            }
          }
          else if (cap_state_ == CaptureState::Recording)
          {
            if (req_.cancel_requested)
            {
              stop_recording_locked(false, "Capture interrupted.");
            }
            else if (now >= req_.wall_end_deadline)
            {
              stop_recording_locked(true, "");
            }
          }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
  }

  std::unique_ptr<Metavision::Device> device_;
  Metavision::I_EventsStream *i_events_stream_{nullptr};
  Metavision::I_CameraSynchronization *i_camera_sync_{nullptr};
  Metavision::I_Geometry *i_geometry_{nullptr};

  stereo_sync::Evt3TimestampTracker tracker_;
  bool slave_mode_{false};
  bool stream_started_{false};
  std::atomic<bool> stop_thread_{false};
  std::atomic<bool> stream_error_{false};
  std::thread stream_thread_;

  std::mutex cap_mutex_;
  std::condition_variable cap_cv_;
  CaptureState cap_state_{CaptureState::Idle};
  CaptureRequest req_;
  CaptureResult cap_result_;
};

// ============================================================
// Slave Role
// ============================================================
int run_slave(const ProgramOptions &opt, const char *argv0)
{
  if (!prepare_output_dir(opt.output_dir))
  {
    return 1;
  }

  std::vector<std::pair<int, int>> hot_pixels;
  std::string dev_path = opt.subdev_path;

#ifdef __linux__
  if (!opt.no_mask)
  {
    const std::string hp_path = stereo_mask::resolve_hot_pixel_config(argv0, "slave", opt.hot_pixels_path);
    if (!hp_path.empty())
    {
      if (!stereo_mask::load_hot_pixels(hp_path, hot_pixels))
      {
        std::cerr << "[WARN] Failed to load hot pixel data from: " << hp_path
                  << ". Continuing without mask." << std::endl;
        hot_pixels.clear();
      }
    }
    else
    {
      std::cerr << "[WARN] Slave hot pixel config not found (config/hot_pixels_slave.json). "
                << "Continuing without mask." << std::endl;
    }
  }
  else
  {
    std::cout << "[INFO] Hot pixel masking disabled (--no-mask)." << std::endl;
  }

  if (dev_path.empty() && !hot_pixels.empty())
  {
    dev_path = stereo_mask::find_sensor_subdev();
    if (dev_path.empty())
    {
      dev_path = "/dev/v4l-subdev0";
      std::cerr << "[WARN] Sensor subdevice not found. Falling back to: " << dev_path << std::endl;
    }
  }
#else
  (void)argv0;
  std::cerr << "[WARN] Hot pixel masking is only supported on Linux (V4L2)." << std::endl;
#endif

  stereo_net::TcpServer server;
  std::string srv_err;
  if (!server.bind_and_listen(opt.bind_addr, opt.port, srv_err))
  {
    std::cerr << "[ERROR] " << srv_err << std::endl;
    return 1;
  }

  std::cout << "[SLAVE] Output directory : " << opt.output_dir << std::endl;
  std::cout << "[SLAVE] Listening on     : " << opt.bind_addr << ":" << server.bound_port() << std::endl;
  std::cout << "[SLAVE] Waiting for Master connection..." << std::endl;

  std::string peer_ip;
  stereo_net::TcpSocket client = server.accept_client(-1, &peer_ip, &g_interrupted);
  if (!client.is_open())
  {
    std::cout << "[SLAVE] Interrupted before Master connected." << std::endl;
    return 0;
  }
  std::cout << "[SLAVE] Master connected from " << peer_ip << std::endl;

  CameraStreamController controller;
  bool device_opened = false;
  int sensor_w = 320;
  int sensor_h = 320;
  bool mask_applied = false;
  bool quit_cleanly = false;
  bool error_occurred = false;

  while (!g_interrupted && !controller.has_stream_error())
  {
    std::string line;
    const int rret = client.recv_line(line, 500, &g_interrupted);
    if (rret == 0)
    {
      continue;
    }
    if (rret < 0)
    {
      std::cout << "\n[SLAVE] Master disconnected." << std::endl;
      break;
    }

    const auto tokens = stereo_net::split_tab(line);
    if (tokens.empty() || tokens[0].empty())
    {
      continue;
    }

    const std::string &cmd = tokens[0];
    if (cmd == "HELLO")
    {
      if (!device_opened)
      {
        std::string open_err;
        if (!controller.open_device(opt.serial, sensor_w, sensor_h, open_err))
        {
          std::cerr << "[ERROR] " << open_err << std::endl;
          client.send_line(stereo_net::join_tab({"ERR", "CAMERA_OPEN_FAILED", open_err}));
          error_occurred = true;
          break;
        }
        device_opened = true;
        std::cout << "[SLAVE] Camera opened (" << sensor_w << "x" << sensor_h << ")." << std::endl;
      }
      client.send_line(stereo_net::join_tab({
          "OK",
          "HELLO",
          std::to_string(sensor_w),
          std::to_string(sensor_h),
          std::to_string(hot_pixels.size()),
      }));
    }
    else if (cmd == "START_SLAVE")
    {
      if (!device_opened)
      {
        client.send_line(stereo_net::join_tab({"ERR", "NOT_INITIALIZED", "Call HELLO first."}));
        continue;
      }
      std::string start_err;
      if (!controller.start_stream(false, start_err))
      {
        std::cerr << "[ERROR] " << start_err << std::endl;
        client.send_line(stereo_net::join_tab({"ERR", "SLAVE_START_FAILED", start_err}));
        error_occurred = true;
        break;
      }
      std::cout << "[SLAVE] Stream started in Slave mode. Waiting for Master sync..." << std::endl;
      client.send_line(stereo_net::join_tab({"OK", "SLAVE_STARTED"}));
    }
    else if (cmd == "WAIT_SYNC")
    {
      int timeout_ms = 10000;
      if (tokens.size() >= 2)
      {
        timeout_ms = std::max(100, std::atoi(tokens[1].c_str()));
      }
      if (controller.wait_for_sync(timeout_ms, &g_interrupted))
      {
        const uint64_t ts = controller.current_ts_us();
        std::cout << "[SLAVE] Master sync established! hw_ts_us=" << ts << std::endl;
        client.send_line(stereo_net::join_tab({"OK", "SYNCED", std::to_string(ts)}));
      }
      else
      {
        std::cerr << "[ERROR] Timed out waiting for Master hardware sync signal." << std::endl;
        client.send_line(stereo_net::join_tab({"ERR", "SYNC_TIMEOUT", "No Master clock detected on Sync pin."}));
        error_occurred = true;
        break;
      }
    }
    else if (cmd == "APPLY_MASK")
    {
      int warmup_ms = 5000;
      if (tokens.size() >= 2)
      {
        warmup_ms = std::max(0, std::atoi(tokens[1].c_str()));
      }
      if (hot_pixels.empty())
      {
        client.send_line(stereo_net::join_tab({"OK", "MASK_SKIPPED", "0"}));
        continue;
      }

      if (warmup_ms > 0)
      {
        std::cout << "[SLAVE] Waiting " << (static_cast<double>(warmup_ms) / 1000.0)
                  << "s for sensor stabilization before applying hot pixel mask..." << std::endl;
        if (!interruptible_sleep_ms(warmup_ms))
        {
          break;
        }
      }

#ifdef __linux__
      if (stereo_mask::apply_hotpixel_mask(dev_path, hot_pixels))
      {
        mask_applied = true;
        client.send_line(stereo_net::join_tab({"OK", "MASK_APPLIED", std::to_string(hot_pixels.size())}));
      }
      else
      {
        client.send_line(stereo_net::join_tab({"WARN", "MASK_FAILED", "V4L2 ioctl failed on Slave."}));
      }
#else
      client.send_line(stereo_net::join_tab({"OK", "MASK_SKIPPED", "0"}));
#endif
    }
    else if (cmd == "REC")
    {
      if (tokens.size() < 5)
      {
        client.send_line(stereo_net::join_tab({"ERR", "BAD_ARGS", "Usage: REC filename t_start t_end dur_ms"}));
        continue;
      }
      const std::string &filename = tokens[1];
      if (!is_safe_remote_filename(filename))
      {
        client.send_line(stereo_net::join_tab({"ERR", "INVALID_FILENAME", filename}));
        continue;
      }

      const uint64_t t_start_us = std::strtoull(tokens[2].c_str(), nullptr, 10);
      const uint64_t t_end_us = std::strtoull(tokens[3].c_str(), nullptr, 10);
      const uint64_t duration_ms = std::strtoull(tokens[4].c_str(), nullptr, 10);

      const uint64_t now_us = controller.current_ts_us();
      const uint64_t expected_wait_ms = (t_start_us > now_us) ? ((t_start_us - now_us) / 1000ULL) : 0ULL;
      const std::filesystem::path out_path = (opt.output_dir / filename).lexically_normal();

      std::cout << "[SLAVE] Scheduled REC: " << out_path.string()
                << " (target=[" << t_start_us << ", " << t_end_us << "] us)" << std::endl;

      if (!controller.schedule_capture(out_path, t_start_us, t_end_us, expected_wait_ms, duration_ms))
      {
        client.send_line(stereo_net::join_tab({"ERR", "REC_BUSY", "Camera stream not idle or stream error."}));
        continue;
      }

      const uint64_t wait_timeout_ms = expected_wait_ms + duration_ms + 7000ULL;
      const auto res = controller.wait_capture_done(wait_timeout_ms, &g_interrupted);
      if (!res.ok)
      {
        std::cerr << "[ERROR] Slave capture failed: " << res.error_msg << std::endl;
        std::error_code rm_ec;
        std::filesystem::remove(out_path, rm_ec);
        client.send_line(stereo_net::join_tab({"ERR", "REC_FAILED", res.error_msg}));
        continue;
      }

      std::cout << "[SLAVE] Saved " << out_path.string() << " (" << res.file_size
                << " bytes, hw=[" << res.summary.actual_start_hw_ts_us
                << ", " << res.summary.actual_end_hw_ts_us
                << "] us, loop=" << res.summary.first_time_high_loop << ")" << std::endl;

      client.send_line(stereo_net::join_tab({
          "OK",
          "REC_DONE",
          std::to_string(res.file_size),
          std::to_string(res.summary.actual_start_hw_ts_us),
          std::to_string(res.summary.actual_end_hw_ts_us),
          std::to_string(res.summary.first_time_high_hw_ts_us),
          std::to_string(res.summary.first_time_high_loop),
          res.summary.has_first_time_high ? "1" : "0",
      }));
    }
    else if (cmd == "REDO")
    {
      if (tokens.size() < 2 || !is_safe_remote_filename(tokens[1]))
      {
        client.send_line(stereo_net::join_tab({"ERR", "INVALID_FILENAME", "Missing or unsafe filename"}));
        continue;
      }
      const std::filesystem::path target_path = (opt.output_dir / tokens[1]).lexically_normal();
      std::error_code rm_ec;
      const bool removed = std::filesystem::remove(target_path, rm_ec);
      if (rm_ec)
      {
        client.send_line(stereo_net::join_tab({"ERR", "REDO_FAILED", rm_ec.message()}));
      }
      else if (removed)
      {
        std::cout << "[SLAVE] Redo deleted: " << target_path.string() << std::endl;
        client.send_line(stereo_net::join_tab({"OK", "REDO_DELETED"}));
      }
      else
      {
        client.send_line(stereo_net::join_tab({"OK", "REDO_MISSING"}));
      }
    }
    else if (cmd == "PING")
    {
      client.send_line(stereo_net::join_tab({"OK", "PONG", std::to_string(controller.current_ts_us())}));
    }
    else if (cmd == "QUIT")
    {
      std::cout << "[SLAVE] Received QUIT from Master." << std::endl;
      client.send_line(stereo_net::join_tab({"OK", "BYE"}));
      quit_cleanly = true;
      break;
    }
    else
    {
      client.send_line(stereo_net::join_tab({"ERR", "UNKNOWN_CMD", cmd}));
    }
  }

#ifdef __linux__
  if (mask_applied)
  {
    std::cout << "[SLAVE] Clearing hot pixel mask..." << std::endl;
    std::vector<std::pair<int, int>> empty_list;
    stereo_mask::apply_hotpixel_mask(dev_path, empty_list);
  }
#endif

  controller.stop_stream();
  client.close_socket();
  server.close_server();
  std::cout << "[SLAVE] Exiting." << std::endl;
  return (error_occurred || controller.has_stream_error() || (!quit_cleanly && g_interrupted == 0)) ? 1 : 0;
}

// ============================================================
// Master Role
// ============================================================
struct LastStereoRecording
{
  std::filesystem::path master_path;
  std::filesystem::path sync_json_path;
  std::string remote_filename;
  std::string class_name;
  long long trial_number = 0;
};

bool execute_stereo_redo(stereo_net::TcpSocket &slave_sock,
                         std::optional<LastStereoRecording> &last_recording,
                         size_t &recorded_count)
{
  if (!last_recording.has_value())
  {
    print_status_banner(std::cout, false, StatusBannerKind::Warning, {
        "[WARN] No previous recording to redo.",
        "Only the immediately preceding capture",
        "in this session can be redone.",
    });
    return false;
  }

  const LastStereoRecording prev = *last_recording;

  // Ask Slave to delete its file first
  if (!slave_sock.send_line(stereo_net::join_tab({"REDO", prev.remote_filename})))
  {
    print_status_banner(std::cerr, true, StatusBannerKind::Error, {
        "[ERROR] Redo FAILED!",
        "Lost connection to Slave while sending REDO.",
        "File : " + prev.remote_filename,
    });
    return false;
  }

  std::string reply;
  const int rret = slave_sock.recv_line(reply, 5000, &g_interrupted);
  if (rret <= 0)
  {
    print_status_banner(std::cerr, true, StatusBannerKind::Error, {
        "[ERROR] Redo FAILED!",
        "No reply from Slave for REDO.",
        "File : " + prev.remote_filename,
    });
    return false;
  }

  const auto tokens = stereo_net::split_tab(reply);
  if (tokens.empty() || tokens[0] != "OK")
  {
    print_status_banner(std::cerr, true, StatusBannerKind::Error, {
        "[ERROR] Slave Redo FAILED!",
        "Reply: " + reply,
    });
    return false;
  }

  std::error_code rm_ec;
  const bool removed_master = std::filesystem::remove(prev.master_path, rm_ec);
  if (rm_ec)
  {
    print_status_banner(std::cerr, true, StatusBannerKind::Error, {
        "[ERROR] Master Redo FAILED!",
        "Could not delete Master file.",
        "File : " + prev.master_path.string(),
        "Reason: " + rm_ec.message(),
    });
    return false;
  }

  std::error_code json_ec;
  std::filesystem::remove(prev.sync_json_path, json_ec);

  last_recording.reset();
  if (recorded_count > 0)
  {
    --recorded_count;
  }

  std::vector<std::string> redo_lines;
  redo_lines.emplace_back(removed_master
                              ? "[REDO] Deleted Master & Slave capture!"
                              : "[REDO] Master file already missing; Slave cleaned.");
  if (!prev.class_name.empty())
  {
    redo_lines.emplace_back("Class: " + prev.class_name);
  }
  redo_lines.emplace_back("File : " + prev.master_path.string());
  redo_lines.emplace_back("Returning to trial " + std::to_string(prev.trial_number) + ".");
  print_status_banner(std::cout, false, StatusBannerKind::Warning, redo_lines);
  return true;
}

int run_master(const ProgramOptions &opt, const char *argv0)
{
  // ---- 1. Load recording config ----
  event_recorder::RecordingConfig recording_config;
  std::string recording_config_path;
  if (!opt.recording_config_arg.empty())
  {
    recording_config_path = opt.recording_config_arg;
    std::string cfg_error;
    if (!event_recorder::load_recording_config(recording_config_path, recording_config, cfg_error))
    {
      std::cerr << "[ERROR] Failed to load recording config '" << recording_config_path
                << "': " << cfg_error << std::endl;
      return 1;
    }
  }
  else
  {
    recording_config_path = event_recorder::resolve_config_file(argv0, "recording_config.json");
    if (!recording_config_path.empty())
    {
      std::string cfg_error;
      if (!event_recorder::load_recording_config(recording_config_path, recording_config, cfg_error))
      {
        std::cerr << "[ERROR] Failed to load recording config '" << recording_config_path
                  << "': " << cfg_error << std::endl;
        return 1;
      }
    }
    else
    {
      std::cerr << "[WARN] Recording config not found (config/recording_config.json). "
                << "Using sequential numeric naming (000.raw, 001.raw, ...)." << std::endl;
    }
  }

  if (!prepare_output_dir(opt.output_dir))
  {
    return 1;
  }

  // ---- 2. Load Master hot pixel config ----
  std::vector<std::pair<int, int>> master_hot_pixels;
  std::string dev_path = opt.subdev_path;
#ifdef __linux__
  if (!opt.no_mask)
  {
    const std::string hp_path = stereo_mask::resolve_hot_pixel_config(argv0, "master", opt.hot_pixels_path);
    if (!hp_path.empty())
    {
      if (!stereo_mask::load_hot_pixels(hp_path, master_hot_pixels))
      {
        std::cerr << "[WARN] Failed to load hot pixel data from: " << hp_path
                  << ". Master will record without mask." << std::endl;
        master_hot_pixels.clear();
      }
    }
    else
    {
      std::cerr << "[WARN] Master hot pixel config not found (config/hot_pixels_master.json). "
                << "Master will record without mask." << std::endl;
    }
  }
  else
  {
    std::cout << "[INFO] Hot pixel masking disabled (--no-mask)." << std::endl;
  }

  if (dev_path.empty() && !master_hot_pixels.empty())
  {
    dev_path = stereo_mask::find_sensor_subdev();
    if (dev_path.empty())
    {
      dev_path = "/dev/v4l-subdev0";
      std::cerr << "[WARN] Sensor subdevice not found. Falling back to: " << dev_path << std::endl;
    }
  }
#endif

  // ---- 3. Connect to Slave over TCP ----
  std::cout << "[MASTER] Connecting to Slave at " << opt.slave_host << ":" << opt.port << "..." << std::endl;
  stereo_net::TcpSocket slave_sock = stereo_net::TcpSocket::connect_to_host(
      opt.slave_host, opt.port, 15000, &g_interrupted);
  if (!slave_sock.is_open())
  {
    std::cerr << "[ERROR] Failed to connect to Slave at " << opt.slave_host << ":" << opt.port
              << ". Make sure --slave is running first." << std::endl;
    return 1;
  }
  std::cout << "[MASTER] Connected to Slave." << std::endl;

  auto send_and_expect = [&](const std::string &msg,
                             std::vector<std::string> &out_tokens,
                             int timeout_ms) -> bool {
    if (!slave_sock.send_line(msg))
    {
      std::cerr << "[ERROR] Failed to send command to Slave: " << msg << std::endl;
      return false;
    }
    std::string reply;
    const int rret = slave_sock.recv_line(reply, timeout_ms, &g_interrupted);
    if (rret <= 0)
    {
      std::cerr << "[ERROR] Lost connection or timed out waiting for Slave reply to: " << msg << std::endl;
      return false;
    }
    out_tokens = stereo_net::split_tab(reply);
    if (out_tokens.empty())
    {
      std::cerr << "[ERROR] Empty reply from Slave." << std::endl;
      return false;
    }
    if (out_tokens[0] == "ERR")
    {
      std::cerr << "[ERROR] Slave error: " << reply << std::endl;
      return false;
    }
    return true;
  };

  std::vector<std::string> tokens;
  if (!send_and_expect("HELLO", tokens, 10000))
  {
    return 1;
  }
  const int slave_w = (tokens.size() >= 3) ? std::atoi(tokens[2].c_str()) : 320;
  const int slave_h = (tokens.size() >= 4) ? std::atoi(tokens[3].c_str()) : 320;
  const size_t slave_hp_count = (tokens.size() >= 5) ? static_cast<size_t>(std::strtoull(tokens[4].c_str(), nullptr, 10)) : 0;
  std::cout << "[MASTER] Slave ready (" << slave_w << "x" << slave_h
            << ", hot_pixels=" << slave_hp_count << ")." << std::endl;

  // ---- 4. Open Master camera ----
  CameraStreamController controller;
  int master_w = 320;
  int master_h = 320;
  std::string open_err;
  if (!controller.open_device(opt.serial, master_w, master_h, open_err))
  {
    std::cerr << "[ERROR] " << open_err << std::endl;
    slave_sock.send_line("QUIT");
    return 1;
  }

  std::cout << "[INFO] Master geometry : " << master_w << " x " << master_h << std::endl;
  std::cout << "[INFO] Output directory: " << opt.output_dir << std::endl;
  std::cout << "[INFO] Duration/trial  : " << opt.recording_duration << "s" << std::endl;
  if (!recording_config_path.empty())
  {
    std::cout << "[INFO] Recording config: " << recording_config_path << std::endl;
  }
  if (!recording_config.classes.empty())
  {
    std::cout << "[INFO] Class rotation (" << recording_config.classes.size() << " classes): ";
    for (size_t i = 0; i < recording_config.classes.size(); ++i)
    {
      if (i > 0)
      {
        std::cout << " -> ";
      }
      std::cout << recording_config.classes[i];
    }
    std::cout << std::endl;
  }
  if (recording_config.total_trials > 0)
  {
    std::cout << "[INFO] Total trials    : " << recording_config.total_trials << std::endl;
  }

  // ---- 5. Start Slave first, then Master (hardware sync requirement) ----
  if (!send_and_expect("START_SLAVE", tokens, 10000))
  {
    slave_sock.send_line("QUIT");
    return 1;
  }

  std::string start_err;
  if (!controller.start_stream(true, start_err))
  {
    std::cerr << "[ERROR] " << start_err << std::endl;
    slave_sock.send_line("QUIT");
    return 1;
  }

  if (!controller.wait_for_sync(5000, &g_interrupted))
  {
    std::cerr << "[ERROR] Master camera did not produce valid EVT3 timestamps within 5s." << std::endl;
    slave_sock.send_line("QUIT");
    controller.stop_stream();
    return 1;
  }
  std::cout << "[INFO] Master clock running (hw_ts_us=" << controller.current_ts_us() << ")." << std::endl;

  if (!send_and_expect("WAIT_SYNC\t10000", tokens, 12000))
  {
    slave_sock.send_line("QUIT");
    controller.stop_stream();
    return 1;
  }
  const std::string slave_sync_ts = (tokens.size() >= 3) ? tokens[2] : "?";
  std::cout << "[INFO] Hardware stereo sync established! (Master ts="
            << controller.current_ts_us() << " us, Slave ts=" << slave_sync_ts << " us)" << std::endl;

  // ---- 6. Startup warmup & independent hot pixel mask apply ----
  bool master_mask_applied = false;
  const int warmup_ms = static_cast<int>(std::lround(opt.warmup_sec * 1000.0f));
  const bool need_master_mask = !master_hot_pixels.empty();
  const bool need_slave_mask = (slave_hp_count > 0);

  if (need_master_mask || need_slave_mask)
  {
    if (warmup_ms > 0)
    {
      std::cout << "[INFO] Waiting " << opt.warmup_sec
                << "s for sensor stabilization before applying hot pixel masks..." << std::endl;
    }

    if (need_slave_mask)
    {
      if (!slave_sock.send_line(stereo_net::join_tab({"APPLY_MASK", std::to_string(warmup_ms)})))
      {
        std::cerr << "[ERROR] Failed to send APPLY_MASK to Slave." << std::endl;
        controller.stop_stream();
        return 1;
      }
    }

    if (warmup_ms > 0)
    {
      interruptible_sleep_ms(warmup_ms);
    }

#ifdef __linux__
    if (!g_interrupted && !controller.has_stream_error() && need_master_mask)
    {
      master_mask_applied = stereo_mask::apply_hotpixel_mask(dev_path, master_hot_pixels);
      if (!master_mask_applied)
      {
        std::cerr << "[WARN] Continuing without Master hot pixel mask." << std::endl;
      }
    }
#endif

    if (need_slave_mask && !g_interrupted)
    {
      std::string mask_reply;
      const int rret = slave_sock.recv_line(mask_reply, warmup_ms + 10000, &g_interrupted);
      if (rret <= 0)
      {
        std::cerr << "[ERROR] Lost connection to Slave during hot pixel mask setup." << std::endl;
#ifdef __linux__
        if (master_mask_applied)
        {
          stereo_mask::apply_hotpixel_mask(dev_path, {});
        }
#endif
        controller.stop_stream();
        return 1;
      }
      const auto mtokens = stereo_net::split_tab(mask_reply);
      if (!mtokens.empty() && mtokens[0] == "WARN")
      {
        std::cerr << "[WARN] Slave hot pixel mask warning: " << mask_reply << std::endl;
      }
      else
      {
        std::cout << "[INFO] Slave hot pixel mask status: " << mask_reply << std::endl;
      }
    }
  }

  // ---- 7. Interactive continuous stereo recording loop ----
  size_t recorded_count = 0;
  std::optional<LastStereoRecording> last_recording;
  bool finish_banner_shown = false;
  bool slave_disconnected = false;

  const uint64_t duration_us = static_cast<uint64_t>(
      std::llround(static_cast<double>(opt.recording_duration) * 1e6));
  const uint64_t duration_ms = std::max<uint64_t>(1, duration_us / 1000ULL);
  const uint64_t lead_us = static_cast<uint64_t>(opt.lead_ms) * 1000ULL;

  auto wait_for_command_line = [&](std::string &out_line) -> bool {
    while (!g_interrupted && !controller.has_stream_error())
    {
      const auto ev = stereo_net::wait_stdin_or_socket(slave_sock.fd(), 250, &g_interrupted);
      if (ev == stereo_net::IdleEvent::Interrupted)
      {
        std::cout << "\n[INFO] Interrupted." << std::endl;
        return false;
      }
      if (ev == stereo_net::IdleEvent::SocketActivity)
      {
        std::string async_line;
        const int rret = slave_sock.recv_line(async_line, 0, &g_interrupted);
        if (rret < 0)
        {
          std::cerr << "\n[ERROR] Slave disconnected unexpectedly!" << std::endl;
          slave_disconnected = true;
          return false;
        }
        if (rret > 0)
        {
          std::cout << "\n[INFO] Message from Slave: " << async_line << std::endl;
        }
        continue;
      }
      if (ev == stereo_net::IdleEvent::StdinReady)
      {
        if (!std::getline(std::cin, out_line))
        {
          std::cout << (g_interrupted ? "\n[INFO] Interrupted." : "\n[INFO] Input stream closed. Exiting.") << std::endl;
          return false;
        }
        return true;
      }
      if (ev == stereo_net::IdleEvent::Error)
      {
        return false;
      }
    }
    return false;
  };

  while (!g_interrupted && !controller.has_stream_error() && !slave_disconnected)
  {
    const event_recorder::RecordingTarget preview_target =
        event_recorder::get_next_recording_target(opt.output_dir, recording_config);
    const bool trials_completed =
        (recording_config.total_trials > 0 && preview_target.trial_number > recording_config.total_trials);

    if (trials_completed)
    {
      if (!last_recording.has_value())
      {
        if (recorded_count == 0)
        {
          std::cout << "[INFO] Target total trials (" << recording_config.total_trials
                    << ") already reached." << std::endl;
        }
        print_finish_banner();
        break;
      }

      if (!finish_banner_shown)
      {
        print_finish_banner();
        finish_banner_shown = true;
      }
      flush_stdin_if_tty();

      std::cout << "[FINISH] All " << recording_config.total_trials
                << " trial(s) completed | 'q' + Enter: quit | '/' + Enter: redo "
                << std::flush;

      std::string line;
      if (!wait_for_command_line(line))
      {
        break;
      }

      const std::string cmd = trim_whitespace(line);
      if (cmd == "q" || cmd == "Q")
      {
        break;
      }
      if (cmd == "/")
      {
        if (execute_stereo_redo(slave_sock, last_recording, recorded_count))
        {
          finish_banner_shown = false;
        }
        continue;
      }
      if (cmd.empty())
      {
        print_status_banner(std::cout, false, StatusBannerKind::Warning, {
            "[WARN] All trials are already completed.",
            "Press 'q' + Enter to quit,",
            "or '/' + Enter to redo the last capture.",
        });
        continue;
      }
      print_status_banner(std::cout, false, StatusBannerKind::Warning, {
          "[WARN] Unknown input: '" + truncate_for_display(cmd) + "'",
          "Press 'q' + Enter to quit,",
          "or '/' + Enter to redo the last capture.",
      });
      continue;
    }

    finish_banner_shown = false;
    flush_stdin_if_tty();

    print_trial_header(preview_target.trial_number, recording_config.total_trials);
    std::cout << "[READY] Next: " << preview_target.path.string()
              << " | Press Enter to record (" << opt.recording_duration << "s)";
    if (last_recording.has_value())
    {
      std::cout << " | '/' + Enter: redo";
    }
    std::cout << " " << std::flush;

    std::string line;
    if (!wait_for_command_line(line))
    {
      break;
    }

    const std::string cmd = trim_whitespace(line);
    if (cmd == "q" || cmd == "Q")
    {
      break;
    }
    if (cmd == "/")
    {
      execute_stereo_redo(slave_sock, last_recording, recorded_count);
      continue;
    }
    if (!cmd.empty())
    {
      print_status_banner(std::cout, false, StatusBannerKind::Warning, {
          "[WARN] Unknown input: '" + truncate_for_display(cmd) + "'",
          "Recording was NOT started.",
          "Press Enter to record,",
          "'/' + Enter to redo, or 'q' + Enter to quit.",
      });
      continue;
    }

    // Re-scan output directory right before recording
    const event_recorder::RecordingTarget target =
        event_recorder::get_next_recording_target(opt.output_dir, recording_config);
    const std::filesystem::path &output_path = target.path;
    const std::string remote_filename = output_path.filename().string();

    const uint64_t t_now_us = controller.current_ts_us();
    const stereo_sync::SafeStartSchedule sched =
        stereo_sync::compute_safe_start_timestamp(t_now_us, duration_us, lead_us);
    const uint64_t expected_wait_ms =
        (sched.t_start_us > t_now_us) ? ((sched.t_start_us - t_now_us) / 1000ULL) : 0ULL;

    if (sched.adjusted_for_wrap)
    {
      std::cout << "[SYNC] Approaching 16.777s EVT3 wrap boundary; delaying start by +"
                << std::fixed << std::setprecision(3)
                << (static_cast<double>(sched.extra_wait_us) / 1000.0) << " ms"
                << " (target loop=" << sched.target_start_loop << ")" << std::endl;
    }

    if (target.class_count > 0)
    {
      std::cout << "[REC] Recording [" << target.class_name << "] "
                << remote_filename << " (" << opt.recording_duration
                << "s, hw=[" << sched.t_start_us << ", " << sched.t_end_us << "] us)..."
                << std::endl;
    }
    else
    {
      std::cout << "[REC] Recording " << remote_filename << " (" << opt.recording_duration
                << "s, hw=[" << sched.t_start_us << ", " << sched.t_end_us << "] us)..."
                << std::endl;
    }

    const std::string rec_cmd = stereo_net::join_tab({
        "REC",
        remote_filename,
        std::to_string(sched.t_start_us),
        std::to_string(sched.t_end_us),
        std::to_string(duration_ms),
    });

    if (!slave_sock.send_line(rec_cmd))
    {
      print_status_banner(std::cerr, true, StatusBannerKind::Error, {
          "[ERROR] Lost connection to Slave!",
          "Failed to send REC command.",
          "File : " + remote_filename,
      });
      slave_disconnected = true;
      break;
    }

    if (!controller.schedule_capture(output_path, sched.t_start_us, sched.t_end_us, expected_wait_ms, duration_ms))
    {
      print_status_banner(std::cerr, true, StatusBannerKind::Error, {
          "[ERROR] Master schedule_capture failed!",
          "Camera stream error or busy.",
      });
      break;
    }

    const uint64_t wait_timeout_ms = expected_wait_ms + duration_ms + 8000ULL;
    const auto master_res = controller.wait_capture_done(wait_timeout_ms, &g_interrupted);

    std::string slave_reply;
    const int sret = slave_sock.recv_line(slave_reply, static_cast<int>(wait_timeout_ms + 5000ULL), &g_interrupted);

    const bool interrupted = (g_interrupted != 0);
    const bool had_stream_error = controller.has_stream_error();

    if (had_stream_error || interrupted)
    {
      std::error_code rm_ec;
      std::filesystem::remove(output_path, rm_ec);
      if (sret > 0)
      {
        slave_sock.send_line(stereo_net::join_tab({"REDO", remote_filename}));
        std::string dummy;
        slave_sock.recv_line(dummy, 1000, nullptr);
      }
      print_status_banner(std::cerr, true, StatusBannerKind::Error, {
          had_stream_error ? "[ERROR] Recording FAILED (stream error)!" : "[ERROR] Recording INTERRUPTED!",
          "File : " + output_path.string(),
          "Cleaned up partial trial. Exiting...",
      });
      break;
    }

    bool slave_ok = false;
    std::string slave_err_msg = "No response from Slave.";
    uint64_t slave_size = 0;
    stereo_sync::CaptureTimestampSummary slave_summary;

    if (sret < 0)
    {
      slave_disconnected = true;
      slave_err_msg = "Slave disconnected during recording.";
    }
    else if (sret == 0)
    {
      slave_err_msg = "Timed out waiting for Slave REC_DONE.";
    }
    else
    {
      const auto rtokens = stereo_net::split_tab(slave_reply);
      if (rtokens.size() >= 8 && rtokens[0] == "OK" && rtokens[1] == "REC_DONE")
      {
        slave_ok = true;
        slave_size = std::strtoull(rtokens[2].c_str(), nullptr, 10);
        slave_summary.actual_start_hw_ts_us = std::strtoull(rtokens[3].c_str(), nullptr, 10);
        slave_summary.actual_end_hw_ts_us = std::strtoull(rtokens[4].c_str(), nullptr, 10);
        slave_summary.first_time_high_hw_ts_us = std::strtoull(rtokens[5].c_str(), nullptr, 10);
        slave_summary.first_time_high_loop = std::strtoull(rtokens[6].c_str(), nullptr, 10);
        slave_summary.has_first_time_high = (rtokens[7] == "1");
        if (slave_size == 0)
        {
          slave_ok = false;
          slave_err_msg = "Slave saved 0 bytes.";
        }
      }
      else
      {
        slave_err_msg = slave_reply;
      }
    }

    if (!master_res.ok || !slave_ok)
    {
      // Keep Master & Slave directories strictly paired by cleaning up any partial file on either side.
      std::error_code rm_ec;
      std::filesystem::remove(output_path, rm_ec);
      if (slave_ok && !slave_disconnected)
      {
        slave_sock.send_line(stereo_net::join_tab({"REDO", remote_filename}));
        std::string dummy;
        slave_sock.recv_line(dummy, 2000, &g_interrupted);
      }

      print_status_banner(std::cerr, true, StatusBannerKind::Error, {
          "[ERROR] Stereo Recording FAILED!",
          "File  : " + remote_filename,
          "Master: " + (master_res.ok ? (std::to_string(master_res.file_size) + " bytes") : master_res.error_msg),
          "Slave : " + (slave_ok ? (std::to_string(slave_size) + " bytes") : slave_err_msg),
          "Cleaned up partial files. Press Enter to retry.",
      });
      if (slave_disconnected)
      {
        break;
      }
      continue;
    }

    // Both succeeded! Write .sync.json sidecar metadata.
    const std::filesystem::path sync_json_path = stereo_sync::get_sync_metadata_path(output_path);
    stereo_sync::SyncMetadataRecord meta;
    meta.trial_number = target.trial_number;
    meta.class_name = target.class_name;
    meta.filename = remote_filename;
    meta.duration_sec = opt.recording_duration;
    meta.scheduled_start_hw_ts_us = sched.t_start_us;
    meta.scheduled_end_hw_ts_us = sched.t_end_us;
    meta.adjusted_for_wrap = sched.adjusted_for_wrap;
    meta.master.summary = master_res.summary;
    meta.master.file_size_bytes = master_res.file_size;
    meta.slave.summary = slave_summary;
    meta.slave.file_size_bytes = slave_size;

    std::string meta_err;
    if (!stereo_sync::write_sync_metadata_json(sync_json_path, meta, meta_err))
    {
      std::cerr << "[WARN] " << meta_err << std::endl;
    }

    const int64_t wrap_diff = stereo_sync::compute_wrap_loop_diff(master_res.summary, slave_summary);
    const double overlap_sec = stereo_sync::compute_overlap_seconds(master_res.summary, slave_summary);

    ++recorded_count;
    last_recording = LastStereoRecording{
        output_path,
        sync_json_path,
        remote_filename,
        target.class_name,
        target.trial_number,
    };

    std::ostringstream overlap_oss;
    overlap_oss << std::fixed << std::setprecision(3) << overlap_sec << "s";

    std::vector<std::string> done_lines;
    done_lines.emplace_back(wrap_diff == 0
                                ? "[DONE] Saved Stereo Pair!"
                                : "[DONE] Saved (wrap_loop_diff=" + std::to_string(wrap_diff) + ", recorded in .sync.json)");
    if (target.class_count > 0)
    {
      done_lines.emplace_back("Class : " + target.class_name + " (" +
                              std::to_string(target.class_index + 1) + "/" +
                              std::to_string(target.class_count) + ")");
    }
    done_lines.emplace_back("Master: " + output_path.string() + " (" + std::to_string(master_res.file_size) + " B)");
    done_lines.emplace_back("Slave : " + remote_filename + " (" + std::to_string(slave_size) + " B)");
    done_lines.emplace_back("Sync  : overlap=" + overlap_oss.str() +
                            " | wrap_diff=" + std::to_string(wrap_diff) +
                            " | count=" + std::to_string(recorded_count));

    print_status_banner(std::cout,
                        false,
                        wrap_diff == 0 ? StatusBannerKind::Success : StatusBannerKind::Warning,
                        done_lines);
  }

  // ---- 8. Clean shutdown of Slave and Master ----
  if (!slave_disconnected && slave_sock.is_open())
  {
    std::cout << "[MASTER] Stopping Slave..." << std::endl;
    if (slave_sock.send_line("QUIT"))
    {
      std::string bye;
      slave_sock.recv_line(bye, 5000, nullptr);
    }
    slave_sock.close_socket();
  }

#ifdef __linux__
  if (master_mask_applied)
  {
    std::cout << "[MASTER] Clearing hot pixel mask..." << std::endl;
    std::vector<std::pair<int, int>> empty_list;
    stereo_mask::apply_hotpixel_mask(dev_path, empty_list);
  }
#endif

  controller.stop_stream();
  std::cout << "[MASTER] Exiting. Recorded " << recorded_count << " stereo pair(s)." << std::endl;
  return (controller.has_stream_error() || slave_disconnected) ? 1 : 0;
}

} // namespace

int main(int argc, char *argv[])
{
  ProgramOptions opt;
  const int parse_res = parse_args(argc, argv, opt);
  if (parse_res < 0)
  {
    return 1;
  }
  if (parse_res == 0)
  {
    return 0;
  }

  setup_signal_handlers();

  if (opt.slave_mode)
  {
    return run_slave(opt, argv[0]);
  }
  return run_master(opt, argv[0]);
}
