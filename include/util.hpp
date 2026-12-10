#pragma once

#include "bytes.hpp"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#define LOG(tag, fmt, ...) std::fprintf(stderr, "[" tag "] " fmt "\n" __VA_OPT__(, ) __VA_ARGS__)
#ifdef NDEBUG
#define DLOG(...) ((void)0)
#else
#define DLOG(...) LOG(__VA_ARGS__)
#endif

Bytes concat(std::initializer_list<ByteView> parts);
std::string to_hex(ByteView b);
Bytes from_hex(std::string_view s);

std::filesystem::path data_dir();
std::optional<std::string> read_file(const std::filesystem::path &p);
bool write_file(const std::filesystem::path &p, std::string_view data, bool secret = false);

struct DeviceInfo {
  std::string name;
  std::string id;
  std::string pi;
  uint64_t clockId;

  static DeviceInfo load(std::string name);
};
