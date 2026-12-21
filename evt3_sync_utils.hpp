#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>

namespace stereo_sync {

// EVT3 encodes timestamps using 12-bit TIME_HIGH (bits 23..12) + 12-bit TIME_LOW (bits 11..0),
// wrapping every 2^24 microseconds = 16,777,216 us (~16.777216 s).
constexpr uint64_t EVT3_TIME_LOOP_US = 1ULL << 24;
constexpr uint64_t EVT3_HALF_LOOP_US = EVT3_TIME_LOOP_US / 2;

constexpr uint64_t DEFAULT_GUARD_BEFORE_WRAP_US = 600000ULL; // 600 ms before 24-bit wrap
constexpr uint64_t DEFAULT_GUARD_AFTER_WRAP_US = 300000ULL;  // 300 ms after 24-bit wrap

struct CaptureTimestampSummary
{
  bool has_first_time_high = false;
  uint64_t first_time_high_loop = 0;
  uint64_t first_time_high_hw_ts_us = 0;
  uint64_t actual_start_hw_ts_us = 0;
  uint64_t actual_end_hw_ts_us = 0;
};

class Evt3TimestampTracker
{
public:
  uint64_t current_ts_us() const
  {
    return current_ts_us_.load(std::memory_order_acquire);
  }

  uint64_t current_loop() const
  {
    return loop_count_.load(std::memory_order_acquire);
  }

  bool is_synced() const
  {
    return synced_.load(std::memory_order_acquire);
  }

  bool has_time_base() const
  {
    return has_time_base_.load(std::memory_order_acquire);
  }

  uint64_t packets_seen() const
  {
    return packets_seen_.load(std::memory_order_acquire);
  }

  void begin_capture_tracking()
  {
    capture_summary_ = CaptureTimestampSummary{};
    has_capture_ts_ = false;
    tracking_capture_ = true;
  }

  CaptureTimestampSummary end_capture_tracking()
  {
    tracking_capture_ = false;
    return capture_summary_;
  }

  void feed(const uint8_t *data, size_t byte_size, bool slave_mode)
  {
    packets_seen_.fetch_add(1, std::memory_order_relaxed);
    if (!data || byte_size < 2)
    {
      return;
    }

    for (size_t i = 0; i + 1 < byte_size; i += 2)
    {
      const uint16_t word = static_cast<uint16_t>(data[i]) |
                            (static_cast<uint16_t>(data[i + 1]) << 8);
      const uint8_t type = static_cast<uint8_t>((word >> 12) & 0x0F);
      const uint16_t value = static_cast<uint16_t>(word & 0x0FFF);

      if (type == 0x8) // EVT_TIME_HIGH
      {
        const uint64_t raw_base = static_cast<uint64_t>(value) << 12;

        if (slave_mode && !synced_.load(std::memory_order_relaxed))
        {
          if (value == 0)
          {
            continue;
          }
          synced_.store(true, std::memory_order_release);
          has_time_base_.store(true, std::memory_order_release);
          last_raw_base_ = raw_base;
          loop_count_local_ = 0;
          loop_count_.store(0, std::memory_order_release);
          current_base_us_ = raw_base;
          current_ts_us_.store(current_base_us_, std::memory_order_release);
        }
        else if (!has_time_base_.load(std::memory_order_relaxed))
        {
          has_time_base_.store(true, std::memory_order_release);
          last_raw_base_ = raw_base;
          loop_count_local_ = 0;
          loop_count_.store(0, std::memory_order_release);
          current_base_us_ = raw_base;
          current_ts_us_.store(current_base_us_, std::memory_order_release);
          if (current_base_us_ > 0)
          {
            synced_.store(true, std::memory_order_release);
          }
        }
        else
        {
          if (raw_base < last_raw_base_ &&
              (last_raw_base_ - raw_base) >= EVT3_HALF_LOOP_US)
          {
            ++loop_count_local_;
            loop_count_.store(loop_count_local_, std::memory_order_release);
          }
          last_raw_base_ = raw_base;
          current_base_us_ = loop_count_local_ * EVT3_TIME_LOOP_US + raw_base;
          current_ts_us_.store(current_base_us_, std::memory_order_release);
          if (current_base_us_ > 0)
          {
            synced_.store(true, std::memory_order_release);
          }
        }

        if (tracking_capture_)
        {
          if (!capture_summary_.has_first_time_high)
          {
            capture_summary_.has_first_time_high = true;
            capture_summary_.first_time_high_loop = loop_count_local_;
            capture_summary_.first_time_high_hw_ts_us = current_base_us_;
          }
          record_capture_ts(current_base_us_);
        }
      }
      else if (type == 0x6) // EVT_TIME_LOW
      {
        if (slave_mode && !synced_.load(std::memory_order_relaxed))
        {
          if (value == 0)
          {
            continue;
          }
          synced_.store(true, std::memory_order_release);
          if (!has_time_base_.load(std::memory_order_relaxed))
          {
            has_time_base_.store(true, std::memory_order_release);
            last_raw_base_ = 0;
            loop_count_local_ = 0;
            loop_count_.store(0, std::memory_order_release);
            current_base_us_ = 0;
          }
        }

        if (has_time_base_.load(std::memory_order_relaxed))
        {
          const uint64_t ts = current_base_us_ + static_cast<uint64_t>(value);
          current_ts_us_.store(ts, std::memory_order_release);
          if (ts > 0)
          {
            synced_.store(true, std::memory_order_release);
          }
          if (tracking_capture_)
          {
            record_capture_ts(ts);
          }
        }
      }
    }
  }

private:
  void record_capture_ts(uint64_t ts)
  {
    if (!has_capture_ts_)
    {
      capture_summary_.actual_start_hw_ts_us = ts;
      has_capture_ts_ = true;
    }
    capture_summary_.actual_end_hw_ts_us = ts;
  }

  std::atomic<uint64_t> current_ts_us_{0};
  std::atomic<uint64_t> loop_count_{0};
  std::atomic<bool> synced_{false};
  std::atomic<bool> has_time_base_{false};
  std::atomic<uint64_t> packets_seen_{0};

  uint64_t last_raw_base_{0};
  uint64_t loop_count_local_{0};
  uint64_t current_base_us_{0};

  bool tracking_capture_{false};
  bool has_capture_ts_{false};
  CaptureTimestampSummary capture_summary_{};
};

struct SafeStartSchedule
{
  uint64_t t_start_us = 0;
  uint64_t t_end_us = 0;
  uint64_t target_start_loop = 0;
  bool adjusted_for_wrap = false;
  uint64_t extra_wait_us = 0;
};

inline SafeStartSchedule compute_safe_start_timestamp(
    uint64_t t_now_us,
    uint64_t duration_us,
    uint64_t lead_us,
    uint64_t guard_before_us = DEFAULT_GUARD_BEFORE_WRAP_US,
    uint64_t guard_after_us = DEFAULT_GUARD_AFTER_WRAP_US)
{
  const uint64_t candidate = t_now_us + lead_us;
  const uint64_t loop = candidate / EVT3_TIME_LOOP_US;
  const uint64_t phase = candidate % EVT3_TIME_LOOP_US;

  SafeStartSchedule sched;
  if (guard_before_us + guard_after_us < EVT3_TIME_LOOP_US)
  {
    if (phase >= EVT3_TIME_LOOP_US - guard_before_us)
    {
      sched.t_start_us = (loop + 1) * EVT3_TIME_LOOP_US + guard_after_us;
      sched.adjusted_for_wrap = true;
    }
    else if (phase < guard_after_us)
    {
      sched.t_start_us = loop * EVT3_TIME_LOOP_US + guard_after_us;
      sched.adjusted_for_wrap = true;
    }
    else
    {
      sched.t_start_us = candidate;
      sched.adjusted_for_wrap = false;
    }
  }
  else
  {
    sched.t_start_us = candidate;
    sched.adjusted_for_wrap = false;
  }

  sched.t_end_us = sched.t_start_us + duration_us;
  sched.target_start_loop = sched.t_start_us / EVT3_TIME_LOOP_US;
  sched.extra_wait_us = sched.t_start_us - candidate;
  return sched;
}

struct SideSyncMetadata
{
  CaptureTimestampSummary summary;
  uint64_t file_size_bytes = 0;
};

struct SyncMetadataRecord
{
  long long trial_number = 0;
  std::string class_name;
  std::string filename;
  double duration_sec = 0.0;
  uint64_t scheduled_start_hw_ts_us = 0;
  uint64_t scheduled_end_hw_ts_us = 0;
  bool adjusted_for_wrap = false;
  SideSyncMetadata master;
  SideSyncMetadata slave;
};

namespace detail {

inline std::string escape_json_string(const std::string &s)
{
  std::ostringstream oss;
  for (unsigned char ch : s)
  {
    switch (ch)
    {
    case '"':
      oss << "\\\"";
      break;
    case '\\':
      oss << "\\\\";
      break;
    case '\b':
      oss << "\\b";
      break;
    case '\f':
      oss << "\\f";
      break;
    case '\n':
      oss << "\\n";
      break;
    case '\r':
      oss << "\\r";
      break;
    case '\t':
      oss << "\\t";
      break;
    default:
      if (ch < 0x20)
      {
        oss << "\\u" << std::hex << std::setw(4) << std::setfill('0') << static_cast<unsigned int>(ch) << std::dec;
      }
      else
      {
        oss << static_cast<char>(ch);
      }
      break;
    }
  }
  return oss.str();
}

} // namespace detail

inline double compute_overlap_seconds(const CaptureTimestampSummary &master,
                                      const CaptureTimestampSummary &slave)
{
  if (master.actual_end_hw_ts_us <= master.actual_start_hw_ts_us ||
      slave.actual_end_hw_ts_us <= slave.actual_start_hw_ts_us)
  {
    return 0.0;
  }
  const uint64_t common_start = std::max(master.actual_start_hw_ts_us, slave.actual_start_hw_ts_us);
  const uint64_t common_end = std::min(master.actual_end_hw_ts_us, slave.actual_end_hw_ts_us);
  if (common_end <= common_start)
  {
    return 0.0;
  }
  return static_cast<double>(common_end - common_start) / 1e6;
}

inline int64_t compute_wrap_loop_diff(const CaptureTimestampSummary &master,
                                        const CaptureTimestampSummary &slave)
{
  return static_cast<int64_t>(slave.first_time_high_loop) -
         static_cast<int64_t>(master.first_time_high_loop);
}

inline std::filesystem::path get_sync_metadata_path(const std::filesystem::path &raw_path)
{
  std::filesystem::path p = raw_path;
  p.replace_extension(".sync.json");
  return p;
}

inline bool write_sync_metadata_json(const std::filesystem::path &json_path,
                                     const SyncMetadataRecord &record,
                                     std::string &error_msg)
{
  std::ofstream ofs(json_path);
  if (!ofs.is_open())
  {
    error_msg = "Failed to open metadata file for writing: " + json_path.string();
    return false;
  }

  const int64_t wrap_loop_diff = compute_wrap_loop_diff(record.master.summary, record.slave.summary);
  const double overlap_sec = compute_overlap_seconds(record.master.summary, record.slave.summary);

  auto write_side = [&](const char *name, const SideSyncMetadata &side, bool trailing_comma) {
    ofs << "  \"" << name << "\": {\n"
        << "    \"actual_start_hw_ts_us\": " << side.summary.actual_start_hw_ts_us << ",\n"
        << "    \"actual_end_hw_ts_us\": " << side.summary.actual_end_hw_ts_us << ",\n"
        << "    \"first_time_high_hw_ts_us\": " << side.summary.first_time_high_hw_ts_us << ",\n"
        << "    \"start_wrap_loop\": " << side.summary.first_time_high_loop << ",\n"
        << "    \"has_first_time_high\": " << (side.summary.has_first_time_high ? "true" : "false") << ",\n"
        << "    \"file_size_bytes\": " << side.file_size_bytes << "\n"
        << "  }" << (trailing_comma ? "," : "") << "\n";
  };

  ofs << std::fixed << std::setprecision(6);
  ofs << "{\n"
      << "  \"trial_number\": " << record.trial_number << ",\n"
      << "  \"class_name\": \"" << detail::escape_json_string(record.class_name) << "\",\n"
      << "  \"filename\": \"" << detail::escape_json_string(record.filename) << "\",\n"
      << "  \"duration_sec\": " << record.duration_sec << ",\n"
      << "  \"evt3_time_loop_us\": " << EVT3_TIME_LOOP_US << ",\n"
      << "  \"scheduled_start_hw_ts_us\": " << record.scheduled_start_hw_ts_us << ",\n"
      << "  \"scheduled_end_hw_ts_us\": " << record.scheduled_end_hw_ts_us << ",\n"
      << "  \"adjusted_for_wrap\": " << (record.adjusted_for_wrap ? "true" : "false") << ",\n";
  write_side("master", record.master, true);
  write_side("slave", record.slave, true);
  ofs << "  \"wrap_loop_diff\": " << wrap_loop_diff << ",\n"
      << "  \"overlap_sec\": " << overlap_sec << "\n"
      << "}\n";

  if (!ofs.good())
  {
    error_msg = "Failed while writing metadata file: " + json_path.string();
    return false;
  }
  return true;
}

} // namespace stereo_sync
