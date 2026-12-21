#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "evt3_sync_utils.hpp"
#include "net_protocol.hpp"
#include "recording_config.hpp"

namespace {

void append_evt3_word(std::vector<uint8_t> &buf, uint8_t type, uint16_t value)
{
  const uint16_t word = static_cast<uint16_t>((static_cast<uint16_t>(type & 0x0F) << 12) | (value & 0x0FFF));
  buf.push_back(static_cast<uint8_t>(word & 0xFF));
  buf.push_back(static_cast<uint8_t>((word >> 8) & 0xFF));
}

void test_evt3_tracker_slave_sync_and_wraps()
{
  stereo_sync::Evt3TimestampTracker tracker;
  assert(!tracker.is_synced());
  assert(tracker.current_ts_us() == 0);

  // Slave waiting for Master emits TIME_HIGH=0, TIME_LOW=0
  std::vector<uint8_t> wait_pkt;
  append_evt3_word(wait_pkt, 0x8, 0);
  append_evt3_word(wait_pkt, 0x6, 0);
  tracker.feed(wait_pkt.data(), wait_pkt.size(), true);
  assert(!tracker.is_synced());
  assert(tracker.current_ts_us() == 0);

  // Master starts: TIME_HIGH=1 (4096 us), TIME_LOW=123
  std::vector<uint8_t> sync_pkt;
  append_evt3_word(sync_pkt, 0x8, 1);
  append_evt3_word(sync_pkt, 0x6, 123);
  tracker.feed(sync_pkt.data(), sync_pkt.size(), true);
  assert(tracker.is_synced());
  assert(tracker.current_loop() == 0);
  assert(tracker.current_ts_us() == 4096ULL + 123ULL);

  // Minor backward jitter (non-wrap): TIME_HIGH drops by 1 unit (4096 us) -> must NOT increment loop
  std::vector<uint8_t> jitter_pkt;
  append_evt3_word(jitter_pkt, 0x8, 100);
  append_evt3_word(jitter_pkt, 0x8, 99);
  append_evt3_word(jitter_pkt, 0x6, 50);
  tracker.feed(jitter_pkt.data(), jitter_pkt.size(), true);
  assert(tracker.current_loop() == 0);
  assert(tracker.current_ts_us() == (99ULL << 12) + 50ULL);

  // Approach end of 24-bit loop: TIME_HIGH=4095 (0xFFF)
  std::vector<uint8_t> near_wrap;
  append_evt3_word(near_wrap, 0x8, 4095);
  append_evt3_word(near_wrap, 0x6, 1000);
  tracker.feed(near_wrap.data(), near_wrap.size(), true);
  assert(tracker.current_loop() == 0);
  assert(tracker.current_ts_us() == (4095ULL << 12) + 1000ULL);

  // Begin capture tracking just before wrap, then wrap across loop 0 -> 1 -> 2
  tracker.begin_capture_tracking();

  std::vector<uint8_t> cap_pkt1;
  append_evt3_word(cap_pkt1, 0x8, 4095);
  append_evt3_word(cap_pkt1, 0x6, 2000);
  append_evt3_word(cap_pkt1, 0x8, 0);
  append_evt3_word(cap_pkt1, 0x6, 500);
  tracker.feed(cap_pkt1.data(), cap_pkt1.size(), true);
  assert(tracker.current_loop() == 1);
  assert(tracker.current_ts_us() == stereo_sync::EVT3_TIME_LOOP_US + 500ULL);

  // Second wrap (loop 1 -> 2)
  std::vector<uint8_t> cap_pkt2;
  append_evt3_word(cap_pkt2, 0x8, 4090);
  append_evt3_word(cap_pkt2, 0x8, 2);
  append_evt3_word(cap_pkt2, 0x6, 777);
  tracker.feed(cap_pkt2.data(), cap_pkt2.size(), true);
  assert(tracker.current_loop() == 2);
  assert(tracker.current_ts_us() == 2ULL * stereo_sync::EVT3_TIME_LOOP_US + (2ULL << 12) + 777ULL);

  const auto summary = tracker.end_capture_tracking();
  assert(summary.has_first_time_high);
  assert(summary.first_time_high_loop == 0);
  assert(summary.first_time_high_hw_ts_us == (4095ULL << 12));
  assert(summary.actual_start_hw_ts_us == (4095ULL << 12));
  assert(summary.actual_end_hw_ts_us == 2ULL * stereo_sync::EVT3_TIME_LOOP_US + (2ULL << 12) + 777ULL);
}

void test_safe_start_schedule()
{
  const uint64_t dur = 2500000ULL;
  const uint64_t lead = 200000ULL;

  // 1. Safe interior
  {
    const uint64_t t_now = 5000000ULL;
    const auto s = stereo_sync::compute_safe_start_timestamp(t_now, dur, lead);
    assert(!s.adjusted_for_wrap);
    assert(s.t_start_us == t_now + lead);
    assert(s.t_end_us == s.t_start_us + dur);
    assert(s.target_start_loop == 0);
    assert(s.extra_wait_us == 0);
  }

  // 2. Just before wrap (within 600ms before EVT3_TIME_LOOP_US)
  {
    const uint64_t t_now = stereo_sync::EVT3_TIME_LOOP_US - 500000ULL; // candidate = -300ms before wrap
    const auto s = stereo_sync::compute_safe_start_timestamp(t_now, dur, lead);
    assert(s.adjusted_for_wrap);
    assert(s.t_start_us == stereo_sync::EVT3_TIME_LOOP_US + stereo_sync::DEFAULT_GUARD_AFTER_WRAP_US);
    assert(s.target_start_loop == 1);
    assert(s.t_end_us == s.t_start_us + dur);
  }

  // 3. Just after wrap (within 300ms after wrap)
  {
    const uint64_t t_now = stereo_sync::EVT3_TIME_LOOP_US - 100000ULL; // candidate = +100ms after wrap
    const auto s = stereo_sync::compute_safe_start_timestamp(t_now, dur, lead);
    assert(s.adjusted_for_wrap);
    assert(s.t_start_us == stereo_sync::EVT3_TIME_LOOP_US + stereo_sync::DEFAULT_GUARD_AFTER_WRAP_US);
    assert(s.target_start_loop == 1);
  }

  // 4. Multi-wrap high timestamp stability (loop = 100)
  {
    const uint64_t base = 100ULL * stereo_sync::EVT3_TIME_LOOP_US;
    const uint64_t t_now = base + 4000000ULL;
    const auto s = stereo_sync::compute_safe_start_timestamp(t_now, dur, lead);
    assert(!s.adjusted_for_wrap);
    assert(s.target_start_loop == 100);
    assert(s.t_start_us == base + 4200000ULL);
  }
}

void test_sync_metadata_json(const std::filesystem::path &tmp_dir)
{
  const std::filesystem::path json_path = tmp_dir / "disgust_000.sync.json";
  stereo_sync::SyncMetadataRecord rec;
  rec.trial_number = 1;
  rec.class_name = "disgust";
  rec.filename = "disgust_000.raw";
  rec.duration_sec = 2.5;
  rec.scheduled_start_hw_ts_us = 16770000;
  rec.scheduled_end_hw_ts_us = 19270000;
  rec.adjusted_for_wrap = true;

  rec.master.summary.has_first_time_high = true;
  rec.master.summary.first_time_high_loop = 0;
  rec.master.summary.first_time_high_hw_ts_us = 16769024;
  rec.master.summary.actual_start_hw_ts_us = 16770000;
  rec.master.summary.actual_end_hw_ts_us = 19270500;
  rec.master.file_size_bytes = 123456;

  rec.slave.summary.has_first_time_high = true;
  rec.slave.summary.first_time_high_loop = 1;
  rec.slave.summary.first_time_high_hw_ts_us = 16777216;
  rec.slave.summary.actual_start_hw_ts_us = 16777216;
  rec.slave.summary.actual_end_hw_ts_us = 19271000;
  rec.slave.file_size_bytes = 122000;

  std::string err;
  const bool ok = stereo_sync::write_sync_metadata_json(json_path, rec, err);
  assert(ok);
  assert(std::filesystem::exists(json_path));

  std::ifstream ifs(json_path);
  const std::string content((std::istreambuf_iterator<char>(ifs)),
                            std::istreambuf_iterator<char>());
  assert(content.find("\"class_name\": \"disgust\"") != std::string::npos);
  assert(content.find("\"adjusted_for_wrap\": true") != std::string::npos);
  assert(content.find("\"wrap_loop_diff\": 1") != std::string::npos);
  assert(content.find("\"overlap_sec\": 2.493284") != std::string::npos);
}

void test_net_protocol_loopback()
{
  stereo_net::ignore_sigpipe();

  stereo_net::TcpServer server;
  std::string srv_err;
  assert(server.bind_and_listen("127.0.0.1", 0, srv_err));
  const uint16_t port = server.bound_port();
  assert(port > 0);

  std::thread server_thread([&]() {
    std::string peer_ip;
    stereo_net::TcpSocket client = server.accept_client(5000, &peer_ip, nullptr);
    assert(client.is_open());

    std::string line;
    assert(client.recv_line(line, 2000) == 1);
    assert(line == "HELLO");
    assert(client.send_line("OK\tHELLO\t320\t320\t4"));

    // Receive two pipelined commands
    assert(client.recv_line(line, 2000) == 1);
    assert(line == "REC\tdisgust_000.raw\t100\t2600100\t2500");
    assert(client.recv_line(line, 2000) == 1);
    assert(line == "REDO\tdisgust_000.raw");

    assert(client.send_line("OK\tREC_DONE\t1024\t100\t2600100\t0\t0\t1"));
    assert(client.send_line("OK\tREDO_DELETED"));

    assert(client.recv_line(line, 2000) == 1);
    assert(line == "QUIT");
    assert(client.send_line("OK\tBYE"));

    // Wait for client close -> disconnect detection
    assert(client.recv_line(line, 2000) == -1);
  });

  stereo_net::TcpSocket cli = stereo_net::TcpSocket::connect_to_host("127.0.0.1", port, 5000);
  assert(cli.is_open());

  assert(cli.send_line("HELLO"));
  std::string reply;
  assert(cli.recv_line(reply, 2000) == 1);
  assert(reply == "OK\tHELLO\t320\t320\t4");

  // Send pipelined lines back-to-back
  assert(cli.send_line("REC\tdisgust_000.raw\t100\t2600100\t2500"));
  assert(cli.send_line("REDO\tdisgust_000.raw"));

  assert(cli.recv_line(reply, 2000) == 1);
  assert(reply == "OK\tREC_DONE\t1024\t100\t2600100\t0\t0\t1");
  assert(cli.recv_line(reply, 2000) == 1);
  assert(reply == "OK\tREDO_DELETED");

  assert(cli.send_line("QUIT"));
  assert(cli.recv_line(reply, 2000) == 1);
  assert(reply == "OK\tBYE");

  cli.close_socket();
  server_thread.join();
  server.close_server();
}

void test_recording_config_with_sidecar(const std::filesystem::path &tmp_dir)
{
  // Verify .sync.json sidecar files do not affect .raw rotation
  const std::filesystem::path rec_dir = tmp_dir / "rec";
  std::filesystem::create_directories(rec_dir);
  {
    std::ofstream f1(rec_dir / "disgust_000.raw");
    f1 << "raw";
    std::ofstream f2(rec_dir / "disgust_000.sync.json");
    f2 << "{}";
    std::ofstream f3(rec_dir / "happiness_000.sync.json");
    f3 << "{}";
  }

  event_recorder::RecordingConfig cfg;
  cfg.classes = {"disgust", "happiness", "others"};
  cfg.index_digits = 3;
  cfg.start_index = 0;
  cfg.separator = "_";

  const auto target = event_recorder::get_next_recording_target(rec_dir, cfg);
  assert(target.path.filename() == "happiness_000.raw");
  assert(target.class_name == "happiness");
  assert(target.trial_number == 2);

  // Verify tab/newline in class name or separator is rejected
  const std::filesystem::path bad_cfg_path = tmp_dir / "bad_cfg.json";
  {
    std::ofstream ofs(bad_cfg_path);
    ofs << "{\n  \"classes\": [\"bad\\tname\"],\n  \"separator\": \"_\"\n}\n";
  }
  event_recorder::RecordingConfig bad_cfg;
  std::string err;
  assert(!event_recorder::load_recording_config(bad_cfg_path.string(), bad_cfg, err));

  const std::filesystem::path bad_sep_path = tmp_dir / "bad_sep.json";
  {
    std::ofstream ofs(bad_sep_path);
    ofs << "{\n  \"classes\": [\"good\"],\n  \"separator\": \"\\n\"\n}\n";
  }
  assert(!event_recorder::load_recording_config(bad_sep_path.string(), bad_cfg, err));
}

} // namespace

int main()
{
  const std::filesystem::path tmp_dir =
      std::filesystem::temp_directory_path() / "stereo_event_recorder_tests";
  std::error_code ec;
  std::filesystem::remove_all(tmp_dir, ec);
  std::filesystem::create_directories(tmp_dir, ec);

  test_evt3_tracker_slave_sync_and_wraps();
  std::cout << "[PASS] test_evt3_tracker_slave_sync_and_wraps" << std::endl;

  test_safe_start_schedule();
  std::cout << "[PASS] test_safe_start_schedule" << std::endl;

  test_sync_metadata_json(tmp_dir);
  std::cout << "[PASS] test_sync_metadata_json" << std::endl;

  test_net_protocol_loopback();
  std::cout << "[PASS] test_net_protocol_loopback" << std::endl;

  test_recording_config_with_sidecar(tmp_dir);
  std::cout << "[PASS] test_recording_config_with_sidecar" << std::endl;

  std::filesystem::remove_all(tmp_dir, ec);
  std::cout << "All tests passed!" << std::endl;
  return 0;
}
