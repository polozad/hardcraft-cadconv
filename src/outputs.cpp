#include "outputs.h"

#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

static size_t ext_at(const std::string &path)
{
  const size_t dot = path.find_last_of('.');
  const size_t sep = path.find_last_of("/\\");
  return dot == std::string::npos || (sep != std::string::npos && dot < sep)
             ? path.size() : dot;
}

std::string Outputs::stage(const std::string &path)
{
#ifdef _WIN32
  const unsigned long pid = GetCurrentProcessId();
#else
  const unsigned long pid = static_cast<unsigned long>(getpid());
#endif
  const size_t dot = ext_at(path);
  const std::string tmp = path.substr(0, dot) + "." + std::to_string(pid) +
                          ".tmp" + path.substr(dot);
  staged_.emplace_back(tmp, path);
  return tmp;
}

// One step: a reader of `path` gets the old file or the new one. Windows refuses
// while somebody holds the old file open (a reader, a virus scanner): wait for
// them, five seconds at most.
static bool replace_file(const std::string &tmp, const std::string &path)
{
#ifdef _WIN32
  for (int i = 0; i < 100; ++i)
  {
    if (MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
      return true;
    const DWORD why = GetLastError();
    if (why != ERROR_ACCESS_DENIED && why != ERROR_SHARING_VIOLATION &&
        why != ERROR_LOCK_VIOLATION)
      return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return false;
#else
  return std::rename(tmp.c_str(), path.c_str()) == 0;
#endif
}

void Outputs::publish()
{
  while (!staged_.empty())
  {
    if (!replace_file(staged_.front().first, staged_.front().second))
      throw std::runtime_error("cannot write " + staged_.front().second);
    staged_.erase(staged_.begin());
  }
}

Outputs::~Outputs()
{
  for (const auto &s : staged_)
  {
    std::remove(s.first.c_str());
    // the glb writer's own scratch file, left behind when it fails half way
    std::remove((s.first.substr(0, ext_at(s.first)) + ".bin.tmp").c_str());
  }
}
