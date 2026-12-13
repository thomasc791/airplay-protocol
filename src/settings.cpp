#include "settings.hpp"

#include <algorithm>
#include <charconv>

Settings::Settings(std::filesystem::path file) : file_(std::move(file)) {
  const char *env = std::getenv("AIRPLAY_ALSA_DEVICE");
  output_ = env ? env : "default";
  std::string text = read_file(file_).value_or("");
  for (size_t at = 0; at < text.size();) {
    size_t end = std::min(text.find('\n', at), text.size());
    std::string_view line(text.data() + at, end - at);
    size_t eq = line.find('=');
    std::string_view key = line.substr(0, eq), value = eq == line.npos ? "" : line.substr(eq + 1);
    if (key == "volume") {
      int v = volume_;
      std::from_chars(value.data(), value.data() + value.size(), v);
      volume_ = std::clamp(v, 0, 100);
    } else if (key == "output" && !value.empty()) {
      output_ = value;
    }
    at = end + 1;
  }
}

int Settings::volume() const {
  std::lock_guard lock(mutex_);
  return volume_;
}

std::string Settings::output() const {
  std::lock_guard lock(mutex_);
  return output_;
}

void Settings::set_volume(int volume) {
  std::lock_guard lock(mutex_);
  volume_ = std::clamp(volume, 0, 100);
  save();
}

void Settings::set_output(std::string output) {
  std::lock_guard lock(mutex_);
  output_ = std::move(output);
  save();
}

void Settings::save() const { write_file(file_, "volume=" + std::to_string(volume_) + "\noutput=" + output_ + "\n"); }
