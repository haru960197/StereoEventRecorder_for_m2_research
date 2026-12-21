#pragma once

#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#ifdef __linux__
#include <dirent.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace stereo_mask {

#ifdef __linux__

struct PixelRow
{
  bool dirty;
  // 3 bytes padding inserted automatically before vectors
  uint32_t vectors[10]; // 320 bits = 32 bits * 10
};

struct PixelGrid
{
  uint32_t width;
  uint32_t height;
  PixelRow rows[320];
};

constexpr uint32_t PSEE_ROI_CLASS = 0x4000;
constexpr uint32_t PSEE_CID_ROI_CTRL = V4L2_CID_USER_BASE | PSEE_ROI_CLASS;
constexpr uint32_t GENX320_CID_ROI_PIXEL_ARRAY = PSEE_CID_ROI_CTRL + 8;

inline unsigned long make_iowr(unsigned char type, unsigned int nr, size_t size)
{
  return (3UL << 30) | (static_cast<unsigned long>(size) << 16) |
         (static_cast<unsigned long>(type) << 8) | nr;
}

inline std::string find_sensor_subdev()
{
  const std::string base = "/sys/class/video4linux";
  DIR *dir = opendir(base.c_str());
  if (!dir)
  {
    return "";
  }

  struct dirent *entry;
  while ((entry = readdir(dir)) != nullptr)
  {
    const std::string name_str(entry->d_name);
    if (name_str.find("v4l-subdev") == std::string::npos)
    {
      continue;
    }

    const std::string name_path = base + "/" + name_str + "/name";
    std::ifstream ifs(name_path);
    if (!ifs.is_open())
    {
      continue;
    }

    std::string sensor_name;
    std::getline(ifs, sensor_name);
    ifs.close();

    std::string lower = sensor_name;
    for (auto &c : lower)
    {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }

    if (lower.find("genx320") != std::string::npos ||
        lower.find("psee") != std::string::npos ||
        lower.find("imx636") != std::string::npos)
    {
      closedir(dir);
      const std::string dev_path = "/dev/" + name_str;
      std::cout << "[INFO] Discovered sensor subdevice: " << dev_path
                << " (" << sensor_name << ")" << std::endl;
      return dev_path;
    }
  }
  closedir(dir);
  return "";
}

inline bool apply_hotpixel_mask(const std::string &dev_path_in,
                                const std::vector<std::pair<int, int>> &hot_pixels)
{
  std::string dev_path = dev_path_in;
  if (dev_path.empty())
  {
    dev_path = find_sensor_subdev();
    if (dev_path.empty())
    {
      dev_path = "/dev/v4l-subdev0";
      std::cerr << "[WARN] Sensor subdevice not found. Falling back to: " << dev_path << std::endl;
    }
  }

  PixelGrid grid{};
  grid.width = 320;
  grid.height = 320;

  for (int y = 0; y < 320; ++y)
  {
    grid.rows[y].dirty = false;
    for (int x = 0; x < 10; ++x)
    {
      grid.rows[y].vectors[x] = 0xFFFFFFFF;
    }
  }

  int masked_count = 0;
  for (const auto &[px, py] : hot_pixels)
  {
    if (px < 0 || px >= 320 || py < 0 || py >= 320)
    {
      std::cerr << "[WARN] Hot pixel (" << px << ", " << py
                << ") is out of range [0, 320). Skipping." << std::endl;
      continue;
    }
    const int vector_idx = px / 32;
    const int bit_idx = px % 32;
    grid.rows[py].vectors[vector_idx] &= ~(1u << bit_idx);
    grid.rows[py].dirty = true;
    ++masked_count;
  }

  std::cout << "[INFO] Masking " << masked_count << " hot pixel(s) via V4L2 device: "
            << dev_path << std::endl;

  struct v4l2_ext_control ctrl{};
  ctrl.id = GENX320_CID_ROI_PIXEL_ARRAY;
  ctrl.size = sizeof(grid);
  ctrl.ptr = &grid;

  struct v4l2_ext_controls ctrls{};
  ctrls.which = 0;
  ctrls.count = 1;
  ctrls.controls = &ctrl;

  const unsigned long VIDIOC_S_EXT_CTRLS_CMD = make_iowr('V', 72, sizeof(ctrls));

  const int fd = open(dev_path.c_str(), O_RDWR);
  if (fd < 0)
  {
    std::cerr << "[ERROR] Failed to open V4L2 device: " << dev_path
              << " (errno=" << errno << ")" << std::endl;
    return false;
  }

  const int ret = ioctl(fd, VIDIOC_S_EXT_CTRLS_CMD, &ctrls);
  const int ioctl_errno = errno;
  close(fd);

  if (ret < 0)
  {
    std::cerr << "[ERROR] V4L2 ioctl VIDIOC_S_EXT_CTRLS failed (errno=" << ioctl_errno << ")." << std::endl;
    return false;
  }

  std::cout << "[INFO] Hot pixel mask applied successfully." << std::endl;
  return true;
}

#endif // __linux__

inline std::string resolve_hot_pixel_config(const char *argv0,
                                            const std::string &role,
                                            const std::string &custom_path)
{
  if (!custom_path.empty())
  {
    std::ifstream test(custom_path);
    if (test.good())
    {
      return custom_path;
    }
    std::cerr << "[WARN] Custom hot pixel config not found: " << custom_path << std::endl;
    return "";
  }

  std::vector<std::string> filenames;
  if (!role.empty())
  {
    filenames.push_back("hot_pixels_" + role + ".json");
  }
  filenames.push_back("hot_pixels.json");

  std::vector<std::string> candidates;
  auto add_for_filename = [&](const std::string &fname) {
    candidates.push_back("config/" + fname);
    candidates.push_back("../config/" + fname);

    auto add_exe_dir = [&](const std::filesystem::path &exe_path) {
      if (exe_path.empty())
      {
        return;
      }
      const std::filesystem::path exe_dir = exe_path.parent_path();
      if (exe_dir.empty())
      {
        return;
      }
      candidates.push_back((exe_dir / ".." / "config" / fname).lexically_normal().string());
      candidates.push_back((exe_dir / "config" / fname).lexically_normal().string());
    };

    if (argv0 && argv0[0] != '\0')
    {
      const std::string argv0_str(argv0);
      if (argv0_str.find('/') != std::string::npos || argv0_str.find('\\') != std::string::npos)
      {
        add_exe_dir(std::filesystem::path(argv0_str));
      }
    }

#ifdef __linux__
    {
      std::error_code ec;
      const std::filesystem::path self_exe = std::filesystem::read_symlink("/proc/self/exe", ec);
      if (!ec)
      {
        add_exe_dir(self_exe);
      }
    }
#endif
  };

  for (const auto &fname : filenames)
  {
    add_for_filename(fname);
  }

  for (const auto &path : candidates)
  {
    std::ifstream test(path);
    if (test.good())
    {
      return path;
    }
  }
  return "";
}

inline bool load_hot_pixels(const std::string &path, std::vector<std::pair<int, int>> &out)
{
  std::ifstream ifs(path);
  if (!ifs.is_open())
  {
    std::cerr << "[ERROR] Cannot open hot pixel config: " << path << std::endl;
    return false;
  }

  std::string content((std::istreambuf_iterator<char>(ifs)),
                      std::istreambuf_iterator<char>());
  ifs.close();

  out.clear();

  size_t pos = 0;
  while (pos < content.size())
  {
    pos = content.find('{', pos);
    if (pos == std::string::npos)
    {
      break;
    }

    const size_t end = content.find('}', pos);
    if (end == std::string::npos)
    {
      break;
    }

    const std::string obj = content.substr(pos, end - pos + 1);
    pos = end + 1;

    auto extract_int = [&](const std::string &key) -> std::pair<bool, int> {
      const std::string pattern = "\"" + key + "\"";
      size_t kp = obj.find(pattern);
      if (kp == std::string::npos)
      {
        return {false, 0};
      }
      kp += pattern.size();
      while (kp < obj.size() &&
             (obj[kp] == ' ' || obj[kp] == ':' || obj[kp] == '\t' || obj[kp] == '\n' || obj[kp] == '\r'))
      {
        ++kp;
      }
      if (kp >= obj.size())
      {
        return {false, 0};
      }
      char *endp = nullptr;
      const long val = std::strtol(obj.c_str() + kp, &endp, 10);
      if (endp == obj.c_str() + kp)
      {
        return {false, 0};
      }
      return {true, static_cast<int>(val)};
    };

    auto [xok, xv] = extract_int("x");
    auto [yok, yv] = extract_int("y");

    if (xok && yok)
    {
      out.emplace_back(xv, yv);
    }
  }

  std::cout << "[INFO] Loaded " << out.size() << " hot pixel(s) from: " << path << std::endl;
  return !out.empty() || content.find("\"hot_pixels\"") != std::string::npos;
}

} // namespace stereo_mask
