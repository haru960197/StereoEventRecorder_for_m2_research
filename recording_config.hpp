#pragma once

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

namespace event_recorder {

struct RecordingConfig
{
  std::vector<std::string> classes;
  int index_digits = 3;
  long long start_index = 0;
  std::string separator = "_";
  long long total_trials = 0;
};

struct RecordingTarget
{
  std::filesystem::path path;
  std::string class_name;
  size_t class_index = 0;
  size_t class_count = 0;
  long long sequence_index = 0;
  long long trial_number = 1;
};

inline bool is_all_ascii_digits(const std::string &str)
{
  if (str.empty())
  {
    return false;
  }
  return std::all_of(str.begin(), str.end(), [](unsigned char ch) {
    return std::isdigit(ch) != 0;
  });
}

inline std::string resolve_config_file(const char *argv0, const std::string &filename)
{
  std::vector<std::string> candidates = {
      "config/" + filename,
      "../config/" + filename,
  };

  auto add_exe_dir_candidates = [&](const std::filesystem::path &exe_path) {
    if (exe_path.empty())
    {
      return;
    }
    const std::filesystem::path exe_dir = exe_path.parent_path();
    if (exe_dir.empty())
    {
      return;
    }
    candidates.push_back((exe_dir / ".." / "config" / filename).lexically_normal().string());
    candidates.push_back((exe_dir / "config" / filename).lexically_normal().string());
  };

  if (argv0 && argv0[0] != '\0')
  {
    const std::string argv0_str(argv0);
    if (argv0_str.find('/') != std::string::npos || argv0_str.find('\\') != std::string::npos)
    {
      add_exe_dir_candidates(std::filesystem::path(argv0_str));
    }
  }

#ifdef __linux__
  {
    std::error_code ec;
    const std::filesystem::path self_exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec)
    {
      add_exe_dir_candidates(self_exe);
    }
  }
#endif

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

namespace detail {

class JsonParser
{
public:
  explicit JsonParser(const std::string &src) : src_(src), pos_(0) {}

  bool parse_recording_config(RecordingConfig &out, std::string &error_msg)
  {
    skip_ws();
    if (!expect('{'))
    {
      return fail("Expected '{' at start of JSON config", error_msg);
    }

    skip_ws();
    if (peek() == '}')
    {
      ++pos_;
      skip_ws();
      if (pos_ != src_.size())
      {
        return fail("Unexpected trailing characters after JSON object", error_msg);
      }
      return true;
    }

    while (true)
    {
      skip_ws();
      std::string key;
      if (!parse_string(key, error_msg))
      {
        return false;
      }

      skip_ws();
      if (!expect(':'))
      {
        return fail("Expected ':' after key '" + key + "'", error_msg);
      }

      skip_ws();
      if (key == "classes")
      {
        if (!parse_classes(out.classes, error_msg))
        {
          return false;
        }
      }
      else if (key == "index_digits")
      {
        long long val = 0;
        if (!parse_integer(val, error_msg))
        {
          return false;
        }
        if (val < 1 || val > 10)
        {
          return fail("'index_digits' must be an integer between 1 and 10", error_msg);
        }
        out.index_digits = static_cast<int>(val);
      }
      else if (key == "start_index")
      {
        long long val = 0;
        if (!parse_integer(val, error_msg))
        {
          return false;
        }
        if (val < 0)
        {
          return fail("'start_index' must be a non-negative integer", error_msg);
        }
        out.start_index = val;
      }
      else if (key == "separator")
      {
        std::string sep;
        if (!parse_string(sep, error_msg))
        {
          return false;
        }
        if (!is_safe_filename_fragment(sep))
        {
          return fail("'separator' must not contain '/', '\\', control characters, or NUL", error_msg);
        }
        out.separator = std::move(sep);
      }
      else if (key == "total_trials")
      {
        long long val = 0;
        if (!parse_integer(val, error_msg))
        {
          return false;
        }
        if (val < 0)
        {
          return fail("'total_trials' must be a non-negative integer", error_msg);
        }
        out.total_trials = val;
      }
      else
      {
        if (!skip_value(error_msg))
        {
          return false;
        }
      }

      skip_ws();
      if (peek() == ',')
      {
        ++pos_;
        continue;
      }
      if (peek() == '}')
      {
        ++pos_;
        break;
      }
      return fail("Expected ',' or '}' in JSON object", error_msg);
    }

    skip_ws();
    if (pos_ != src_.size())
    {
      return fail("Unexpected trailing characters after JSON object", error_msg);
    }
    return true;
  }

private:
  const std::string &src_;
  size_t pos_;

  static bool is_safe_filename_fragment(const std::string &s)
  {
    for (char ch : s)
    {
      if (ch == '/' || ch == '\\' || ch == '\0' ||
          ch == '\t' || ch == '\r' || ch == '\n')
      {
        return false;
      }
    }
    return true;
  }

  void skip_ws()
  {
    while (pos_ < src_.size() &&
           (src_[pos_] == ' ' || src_[pos_] == '\t' || src_[pos_] == '\n' || src_[pos_] == '\r'))
    {
      ++pos_;
    }
  }

  char peek() const
  {
    return pos_ < src_.size() ? src_[pos_] : '\0';
  }

  bool expect(char ch)
  {
    if (pos_ < src_.size() && src_[pos_] == ch)
    {
      ++pos_;
      return true;
    }
    return false;
  }

  bool fail(const std::string &msg, std::string &error_msg) const
  {
    std::ostringstream oss;
    oss << msg << " (at byte offset " << pos_ << ")";
    error_msg = oss.str();
    return false;
  }

  bool parse_string(std::string &out, std::string &error_msg)
  {
    if (!expect('"'))
    {
      return fail("Expected string", error_msg);
    }
    out.clear();
    while (pos_ < src_.size())
    {
      const char ch = src_[pos_++];
      if (ch == '"')
      {
        return true;
      }
      if (static_cast<unsigned char>(ch) < 0x20)
      {
        return fail("Unescaped control character in JSON string", error_msg);
      }
      if (ch == '\\')
      {
        if (pos_ >= src_.size())
        {
          return fail("Unterminated escape sequence in JSON string", error_msg);
        }
        const char esc = src_[pos_++];
        switch (esc)
        {
        case '"':
          out.push_back('"');
          break;
        case '\\':
          out.push_back('\\');
          break;
        case '/':
          out.push_back('/');
          break;
        case 'b':
          out.push_back('\b');
          break;
        case 'f':
          out.push_back('\f');
          break;
        case 'n':
          out.push_back('\n');
          break;
        case 'r':
          out.push_back('\r');
          break;
        case 't':
          out.push_back('\t');
          break;
        case 'u':
        {
          if (pos_ + 4 > src_.size())
          {
            return fail("Incomplete \\u escape in JSON string", error_msg);
          }
          unsigned int cp = 0;
          for (int i = 0; i < 4; ++i)
          {
            const char hx = src_[pos_++];
            cp <<= 4;
            if (hx >= '0' && hx <= '9')
            {
              cp |= static_cast<unsigned int>(hx - '0');
            }
            else if (hx >= 'a' && hx <= 'f')
            {
              cp |= static_cast<unsigned int>(hx - 'a' + 10);
            }
            else if (hx >= 'A' && hx <= 'F')
            {
              cp |= static_cast<unsigned int>(hx - 'A' + 10);
            }
            else
            {
              return fail("Invalid hex digit in \\u escape", error_msg);
            }
          }
          if (cp <= 0x7F)
          {
            out.push_back(static_cast<char>(cp));
          }
          else if (cp <= 0x7FF)
          {
            out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
          }
          else
          {
            out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
          }
          break;
        }
        default:
          return fail(std::string("Unsupported escape sequence \\") + esc, error_msg);
        }
      }
      else
      {
        out.push_back(ch);
      }
    }
    return fail("Unterminated JSON string", error_msg);
  }

  bool parse_integer(long long &out, std::string &error_msg)
  {
    const size_t start = pos_;
    if (pos_ < src_.size() && src_[pos_] == '-')
    {
      ++pos_;
    }
    if (pos_ >= src_.size() || !std::isdigit(static_cast<unsigned char>(src_[pos_])))
    {
      return fail("Expected integer value", error_msg);
    }
    if (src_[pos_] == '0')
    {
      ++pos_;
      if (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_])))
      {
        return fail("Leading zeros are not allowed in JSON numbers", error_msg);
      }
    }
    else
    {
      while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_])))
      {
        ++pos_;
      }
    }
    if (pos_ < src_.size() &&
        (src_[pos_] == '.' || src_[pos_] == 'e' || src_[pos_] == 'E'))
    {
      return fail("Expected integer value, got floating-point number", error_msg);
    }

    const std::string num_str = src_.substr(start, pos_ - start);
    try
    {
      size_t idx = 0;
      out = std::stoll(num_str, &idx, 10);
      if (idx != num_str.size())
      {
        return fail("Invalid integer value '" + num_str + "'", error_msg);
      }
    }
    catch (const std::exception &)
    {
      return fail("Integer value out of range: '" + num_str + "'", error_msg);
    }
    return true;
  }

  bool parse_classes(std::vector<std::string> &out, std::string &error_msg)
  {
    if (!expect('['))
    {
      return fail("Expected '[' for 'classes'", error_msg);
    }

    out.clear();
    std::unordered_set<std::string> seen;

    skip_ws();
    if (peek() == ']')
    {
      ++pos_;
      return true;
    }

    while (true)
    {
      skip_ws();
      std::string cls;
      if (!parse_string(cls, error_msg))
      {
        return false;
      }
      if (cls.empty())
      {
        return fail("Class name must not be empty", error_msg);
      }
      if (!is_safe_filename_fragment(cls) || cls == "." || cls == "..")
      {
        return fail("Invalid class name '" + cls + "'", error_msg);
      }
      if (!seen.insert(cls).second)
      {
        return fail("Duplicate class name '" + cls + "' in 'classes'", error_msg);
      }
      out.push_back(std::move(cls));

      skip_ws();
      if (peek() == ',')
      {
        ++pos_;
        continue;
      }
      if (peek() == ']')
      {
        ++pos_;
        return true;
      }
      return fail("Expected ',' or ']' in 'classes' array", error_msg);
    }
  }

  bool skip_number(std::string &error_msg)
  {
    if (pos_ < src_.size() && src_[pos_] == '-')
    {
      ++pos_;
    }
    if (pos_ >= src_.size() || !std::isdigit(static_cast<unsigned char>(src_[pos_])))
    {
      return fail("Invalid JSON number", error_msg);
    }
    while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_])))
    {
      ++pos_;
    }
    if (pos_ < src_.size() && src_[pos_] == '.')
    {
      ++pos_;
      if (pos_ >= src_.size() || !std::isdigit(static_cast<unsigned char>(src_[pos_])))
      {
        return fail("Invalid fraction in JSON number", error_msg);
      }
      while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_])))
      {
        ++pos_;
      }
    }
    if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E'))
    {
      ++pos_;
      if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-'))
      {
        ++pos_;
      }
      if (pos_ >= src_.size() || !std::isdigit(static_cast<unsigned char>(src_[pos_])))
      {
        return fail("Invalid exponent in JSON number", error_msg);
      }
      while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_])))
      {
        ++pos_;
      }
    }
    return true;
  }

  bool skip_literal(const std::string &lit, std::string &error_msg)
  {
    if (src_.compare(pos_, lit.size(), lit) == 0)
    {
      pos_ += lit.size();
      return true;
    }
    return fail("Unexpected token while parsing JSON", error_msg);
  }

  bool skip_value(std::string &error_msg)
  {
    skip_ws();
    const char ch = peek();
    if (ch == '"')
    {
      std::string dummy;
      return parse_string(dummy, error_msg);
    }
    if (ch == '{')
    {
      ++pos_;
      skip_ws();
      if (peek() == '}')
      {
        ++pos_;
        return true;
      }
      while (true)
      {
        skip_ws();
        std::string dummy_key;
        if (!parse_string(dummy_key, error_msg))
        {
          return false;
        }
        skip_ws();
        if (!expect(':'))
        {
          return fail("Expected ':' in JSON object", error_msg);
        }
        if (!skip_value(error_msg))
        {
          return false;
        }
        skip_ws();
        if (peek() == ',')
        {
          ++pos_;
          continue;
        }
        if (peek() == '}')
        {
          ++pos_;
          return true;
        }
        return fail("Expected ',' or '}' in JSON object", error_msg);
      }
    }
    if (ch == '[')
    {
      ++pos_;
      skip_ws();
      if (peek() == ']')
      {
        ++pos_;
        return true;
      }
      while (true)
      {
        if (!skip_value(error_msg))
        {
          return false;
        }
        skip_ws();
        if (peek() == ',')
        {
          ++pos_;
          continue;
        }
        if (peek() == ']')
        {
          ++pos_;
          return true;
        }
        return fail("Expected ',' or ']' in JSON array", error_msg);
      }
    }
    if (ch == 't')
    {
      return skip_literal("true", error_msg);
    }
    if (ch == 'f')
    {
      return skip_literal("false", error_msg);
    }
    if (ch == 'n')
    {
      return skip_literal("null", error_msg);
    }
    if (ch == '-' || std::isdigit(static_cast<unsigned char>(ch)))
    {
      return skip_number(error_msg);
    }
    return fail("Unexpected character in JSON value", error_msg);
  }
};

inline std::string format_padded_index(long long value, int width)
{
  std::ostringstream oss;
  oss << std::setw(width) << std::setfill('0') << value;
  return oss.str();
}

} // namespace detail

inline bool load_recording_config(const std::string &path,
                                  RecordingConfig &out,
                                  std::string &error_msg)
{
  std::ifstream ifs(path);
  if (!ifs.is_open())
  {
    error_msg = "Cannot open recording config file: " + path;
    return false;
  }

  std::string content((std::istreambuf_iterator<char>(ifs)),
                      std::istreambuf_iterator<char>());
  ifs.close();

  RecordingConfig parsed;
  detail::JsonParser parser(content);
  if (!parser.parse_recording_config(parsed, error_msg))
  {
    return false;
  }

  out = std::move(parsed);
  return true;
}

inline RecordingTarget get_next_recording_target(const std::filesystem::path &output_dir,
                                                   const RecordingConfig &config)
{
  const int digits = std::clamp(config.index_digits, 1, 10);
  const long long base_start = std::max(0LL, config.start_index);

  if (config.classes.empty())
  {
    long long max_index = base_start - 1;
    std::error_code ec;

    for (const auto &entry : std::filesystem::directory_iterator(output_dir, ec))
    {
      if (ec)
      {
        break;
      }
      if (!entry.is_regular_file(ec))
      {
        continue;
      }

      const std::filesystem::path p = entry.path();
      if (p.extension() != ".raw")
      {
        continue;
      }

      const std::string stem = p.stem().string();
      if (!is_all_ascii_digits(stem))
      {
        continue;
      }

      try
      {
        const long long value = std::stoll(stem);
        if (value >= base_start && value > max_index)
        {
          max_index = value;
        }
      }
      catch (const std::exception &)
      {
      }
    }

    long long next_index = max_index + 1;
    auto make_candidate = [&](long long idx) {
      return (output_dir / (detail::format_padded_index(idx, digits) + ".raw")).lexically_normal();
    };

    std::filesystem::path candidate = make_candidate(next_index);
    while (true)
    {
      std::error_code exists_ec;
      if (!std::filesystem::exists(candidate, exists_ec) || exists_ec)
      {
        break;
      }
      ++next_index;
      candidate = make_candidate(next_index);
    }

    RecordingTarget target;
    target.path = std::move(candidate);
    target.class_index = 0;
    target.class_count = 0;
    target.sequence_index = next_index;
    target.trial_number = (next_index - base_start) + 1;
    return target;
  }

  const size_t class_count = config.classes.size();
  const long long num_classes = static_cast<long long>(class_count);
  long long max_slot = -1;
  std::error_code ec;

  for (const auto &entry : std::filesystem::directory_iterator(output_dir, ec))
  {
    if (ec)
    {
      break;
    }
    if (!entry.is_regular_file(ec))
    {
      continue;
    }

    const std::filesystem::path p = entry.path();
    if (p.extension() != ".raw")
    {
      continue;
    }

    const std::string stem = p.stem().string();
    size_t matched_class_idx = class_count;
    size_t matched_prefix_len = 0;

    for (size_t i = 0; i < class_count; ++i)
    {
      const std::string prefix = config.classes[i] + config.separator;
      if (stem.size() <= prefix.size())
      {
        continue;
      }
      if (stem.compare(0, prefix.size(), prefix) != 0)
      {
        continue;
      }
      const std::string suffix = stem.substr(prefix.size());
      if (!is_all_ascii_digits(suffix))
      {
        continue;
      }
      if (prefix.size() > matched_prefix_len)
      {
        matched_prefix_len = prefix.size();
        matched_class_idx = i;
      }
    }

    if (matched_class_idx == class_count)
    {
      continue;
    }

    const std::string digits_part = stem.substr(matched_prefix_len);
    long long value = 0;
    try
    {
      value = std::stoll(digits_part);
    }
    catch (const std::exception &)
    {
      continue;
    }

    if (value < base_start)
    {
      continue;
    }

    const long long round = value - base_start;
    if (round > (LLONG_MAX - static_cast<long long>(matched_class_idx)) / num_classes)
    {
      continue;
    }

    const long long slot = round * num_classes + static_cast<long long>(matched_class_idx);
    if (slot > max_slot)
    {
      max_slot = slot;
    }
  }

  long long next_slot = (max_slot < 0) ? 0 : (max_slot + 1);
  auto make_target = [&](long long slot) {
    const long long seq_idx = base_start + (slot / num_classes);
    const size_t cls_idx = static_cast<size_t>(slot % num_classes);
    const std::string filename =
        config.classes[cls_idx] + config.separator + detail::format_padded_index(seq_idx, digits) + ".raw";
    RecordingTarget target;
    target.path = (output_dir / filename).lexically_normal();
    target.class_name = config.classes[cls_idx];
    target.class_index = cls_idx;
    target.class_count = class_count;
    target.sequence_index = seq_idx;
    target.trial_number = slot + 1;
    return target;
  };

  RecordingTarget target = make_target(next_slot);
  while (true)
  {
    std::error_code exists_ec;
    if (!std::filesystem::exists(target.path, exists_ec) || exists_ec)
    {
      break;
    }
    ++next_slot;
    target = make_target(next_slot);
  }

  return target;
}

} // namespace event_recorder
