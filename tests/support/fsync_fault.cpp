// LD_PRELOAD shim for the power-loss test. The first HERMIT_FSYNC_OK calls to
// fsync() work and record how many bytes of the file they made durable; every
// later call fails with EIO, as if the disk had gone away.
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>

extern "C" int fsync(int fd) {
  using Fn = int (*)(int);
  static const Fn real = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "fsync"));
  static std::atomic<long> calls{0};
  const char* ok = std::getenv("HERMIT_FSYNC_OK");
  const char* log = std::getenv("HERMIT_FSYNC_LOG");
  if (ok == nullptr || log == nullptr) return real(fd);
  if (calls.fetch_add(1) >= std::atol(ok)) {
    errno = EIO;
    return -1;
  }
  struct stat st {};
  if (::fstat(fd, &st) != 0 || real(fd) != 0) return -1;
  char line[32];
  const int n = std::snprintf(line, sizeof line, "%020lld", static_cast<long long>(st.st_size));
  const int out = ::open(log, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
  if (out < 0 || ::pwrite(out, line, static_cast<size_t>(n), 0) != n) std::abort();
  ::close(out);
  return 0;
}
