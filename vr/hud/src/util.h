// Small POSIX helpers shared by the HUD (atomic writes, directory walks, string utilities).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace sfhud {

bool readFile(const std::string& path, std::string& out, size_t maxBytes = 16u << 20);
// Atomically replace `path` (write `<path>.tmp`, chmod, rename) exactly like the Python toolkit.
bool writeFileAtomic(const std::string& path, const std::string& data, unsigned mode = 0644, std::string* err = nullptr);
bool copyFileAtomic(const std::string& src, const std::string& dst, unsigned mode, std::string* err = nullptr);
bool mkdirs(const std::string& path, unsigned mode = 0755);
bool fileExists(const std::string& path);
bool isDir(const std::string& path);
bool isFile(const std::string& path);
double fileMtime(const std::string& path);  // seconds since epoch, -1 when missing
std::vector<std::string> listDir(const std::string& path);  // entry names (no . / ..), sorted
std::string realPath(const std::string& path);
std::string dirName(const std::string& path);
std::string baseName(const std::string& path);
std::string joinPath(const std::string& a, const std::string& b);
std::string homeDir();

double monoMs();     // CLOCK_MONOTONIC in milliseconds
double wallSec();    // CLOCK_REALTIME in seconds

std::string trim(const std::string& s);
std::vector<std::string> split(const std::string& s, char sep);
bool startsWith(const std::string& s, const std::string& prefix);
bool endsWith(const std::string& s, const std::string& suffix);
std::string toLower(std::string s);
std::string strfmt(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
bool parseInt(const std::string& s, long& out);
bool parseDouble(const std::string& s, double& out);

}  // namespace sfhud
