// Extracts chosen symbols from a full-day gzip ITCH file into a small framed binary file.
//   itch_filter <in.gz> <out.itch> AAPL NVDA ...
#include <chrono>
#include <cstdio>
#include <map>
#include <set>
#include <string>

#include "itch/gz_reader.hpp"

int main(int argc, char** argv) try {
  if (argc < 4) {
    std::puts("usage: itch_filter <in.gz> <out.itch> SYMBOL...");
    return 2;
  }
  std::set<std::string> want(argv + 3, argv + argc);
  itch::GzReader in(argv[1]);
  const std::string tmp = std::string(argv[2]) + ".part";
  std::FILE* out = std::fopen(tmp.c_str(), "wb");
  if (!out) throw std::runtime_error("cannot write " + tmp);

  std::vector<char> keep(65536, 0);
  std::map<char, std::uint64_t> types;
  std::uint64_t total = 0, kept = 0, bytes = 0, bad = 0;
  const auto t0 = std::chrono::steady_clock::now();
  const unsigned char* p = nullptr;
  while (in.next(p)) {
    p = in.begin();
    while (in.end() - p >= 2) {
      const std::uint16_t len = itch::load_be<std::uint16_t>(p);
      if (in.end() - p < 2 + len) break;
      const unsigned char* m = p + 2;
      const char type = static_cast<char>(m[0]);
      ++total;
      ++types[type];
      const std::uint16_t spec = itch::message_length(type);
      if (spec != 0) {
        if (spec != len) {
          ++bad;
        } else {
          const std::uint16_t loc = itch::locate(m);
          if (type == 'R') {
            std::string s(reinterpret_cast<const char*>(m + 11), 8);
            s.erase(s.find_last_not_of(' ') + 1);
            if (want.erase(s)) {
              keep[loc] = 1;
              std::printf("%s locate %u\n", s.c_str(), loc);
            }
          }
          if (type == 'S' || keep[loc]) {
            if (std::fwrite(p, 1, 2u + len, out) != 2u + len) throw std::runtime_error("write failed");
            ++kept;
          }
        }
      }
      p = m + len;
      bytes += 2u + len;
    }
  }
  if (in.end() != in.begin()) std::printf("warning: %td trailing bytes\n", in.end() - in.begin());
  if (std::fclose(out) != 0) throw std::runtime_error("close failed");
  std::remove(argv[2]);
  if (std::rename(tmp.c_str(), argv[2]) != 0) throw std::runtime_error("rename failed");

  const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  std::printf("%llu messages, %.1f GB raw, kept %llu, bad lengths %llu, %.0fs\n", (unsigned long long)total, bytes / 1e9,
              (unsigned long long)kept, (unsigned long long)bad, s);
  for (auto& [t, n] : types) std::printf("  %c %llu\n", t, (unsigned long long)n);
  for (auto& s2 : want) std::printf("warning: symbol %s not found\n", s2.c_str());
  return want.empty() && bad == 0 ? 0 : 1;
} catch (const std::exception& e) {
  std::fprintf(stderr, "error: %s\n", e.what());
  return 1;
}
