#pragma once

#include "util.hpp"

#include <mutex>

class Settings {
public:
  explicit Settings(std::filesystem::path file);

  int volume() const;
  std::string output() const;
  void set_volume(int volume);
  void set_output(std::string output);

private:
  std::filesystem::path file_;
  mutable std::mutex mutex_;
  int volume_ = 100;
  std::string output_;

  void save() const;
};
