#include "persist/wal.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <string>
#include <vector>

#include "util/log.h"

namespace hermit::persist {
namespace {

constexpr std::size_t kReplayChunk = 64 * 1024;
// Replay must accept anything append() could legally have written, so the
// parser cap here is the file's own scale, not the network's.
constexpr std::size_t kReplayFrameCap = 512u << 20;
// One huge batch should not pin its buffer for the life of the process.
constexpr std::size_t kMaxIdleBuffer = 4u << 20;

// write() is allowed to be short even for regular files (signals, ENOSPC
// partial). Anything less than "all of it" is a torn record.
bool write_all(int fd, const char* data, std::size_t len) {
  std::size_t off = 0;
  while (off < len) {
    const ssize_t n = ::write(fd, data + off, len - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    off += static_cast<std::size_t>(n);
  }
  return true;
}

}  // namespace

Wal::Wal(Options opts) : opts_(std::move(opts)) {}

Wal::~Wal() {
  if (fd_ >= 0) {
    commit();  // evictions logged after the last batch are still buffered
    if (dirty_) ::fsync(fd_);
    ::close(fd_);
  }
}


std::string Wal::encode(const protocol::Command& cmd) {
  std::string out = "*" + std::to_string(cmd.size()) + "\r\n";
  for (const auto& arg : cmd) {
    out += "$" + std::to_string(arg.size()) + "\r\n";
    out += arg;
    out += "\r\n";
  }
  return out;
}

std::string Wal::dir() const {
  const auto slash = opts_.path.find_last_of('/');
  if (slash == std::string::npos) return ".";
  if (slash == 0) return "/";
  return opts_.path.substr(0, slash);
}

std::string Wal::snapshot_path() const { return dir() + "/snapshot.hdb"; }

WalStatus Wal::fsync_now() {
  if (fd_ < 0) return WalStatus::kIoError;
  if (::fsync(fd_) != 0) {
    logging::error("wal fsync failed: %s", std::strerror(errno));
    return WalStatus::kIoError;
  }
  dirty_ = false;
  return WalStatus::kOk;
}

WalStatus Wal::open_for_append() {
  if (fd_ >= 0) return WalStatus::kOk;
  // O_APPEND makes every write atomic w.r.t. the file offset, so a concurrent
  // writer (or a re-entrant eviction DEL) can never interleave inside a record.
  fd_ = ::open(opts_.path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
  if (fd_ < 0) {
    logging::error("cannot open wal %s: %s", opts_.path.c_str(), std::strerror(errno));
    return WalStatus::kIoError;
  }
  return WalStatus::kOk;
}

WalStatus Wal::append(const protocol::Command& cmd) {
  if (fd_ < 0) return WalStatus::kIoError;
  const std::string record = encode(cmd);
  {
    std::lock_guard<std::mutex> buf(buf_mu_);
    pending_ += record;
    appended_.fetch_add(1, std::memory_order_release);
  }
  return group_commit_ ? WalStatus::kOk : commit();
}

WalStatus Wal::commit() {
  // Everything the caller has executed, or observed through a read, was
  // appended before this load, so covering `target` covers its replies.
  const std::uint64_t target = appended_.load(std::memory_order_acquire);
  if (committed_.load(std::memory_order_acquire) >= target) return WalStatus::kOk;

  std::lock_guard<std::mutex> leader(commit_mu_);
  // Whoever held the lock before us may have flushed our records with theirs.
  if (committed_.load(std::memory_order_relaxed) >= target) return WalStatus::kOk;
  if (failed_ || fd_ < 0) return WalStatus::kIoError;

  std::uint64_t upto = 0;
  {
    std::lock_guard<std::mutex> buf(buf_mu_);
    writing_.swap(pending_);
    upto = appended_.load(std::memory_order_relaxed);
  }
  const bool written = write_all(fd_, writing_.data(), writing_.size());
  if (!written) logging::error("wal write failed: %s", std::strerror(errno));
  writing_.clear();
  if (writing_.capacity() > kMaxIdleBuffer) writing_.shrink_to_fit();
  if (written) dirty_ = true;

  // A failed write may have left a torn record, and a failed fsync may have
  // dropped dirty pages while marking them clean. Neither can be retried.
  if (!written || (opts_.policy == FsyncPolicy::kAlways && fsync_now() != WalStatus::kOk)) {
    failed_ = true;
    return WalStatus::kIoError;
  }
  committed_.store(upto, std::memory_order_release);
  return WalStatus::kOk;
}

WalStatus Wal::tick_fsync(int64_t now_ms) {
  if (opts_.policy != FsyncPolicy::kEverySec) return WalStatus::kOk;
  std::lock_guard<std::mutex> lock(commit_mu_);
  if (!dirty_ || fd_ < 0) return WalStatus::kOk;
  if (now_ms - last_fsync_ms_ < 1000) return WalStatus::kOk;
  const WalStatus st = fsync_now();
  if (st == WalStatus::kOk) last_fsync_ms_ = now_ms;
  else failed_ = true;
  return st;
}

WalStatus Wal::replay(const std::function<void(const protocol::Command&)>& fn) {
  const int rfd = ::open(opts_.path.c_str(), O_RDONLY | O_CLOEXEC);
  if (rfd < 0) {
    if (errno == ENOENT) return WalStatus::kOk;  // first boot: nothing to recover
    logging::error("cannot read wal %s: %s", opts_.path.c_str(), std::strerror(errno));
    return WalStatus::kIoError;
  }

  protocol::RespParser parser(kReplayFrameCap);
  std::vector<char> chunk(kReplayChunk);
  // Bytes belonging to records that parsed COMPLETELY. Re-encoding is exact
  // because append() is the only writer and its encoding is canonical, so this
  // doubles as the truncation point for a torn tail.
  std::uint64_t good_bytes = 0;
  std::uint64_t total_bytes = 0;
  bool corrupt = false;

  for (;;) {
    const ssize_t n = ::read(rfd, chunk.data(), chunk.size());
    if (n < 0) {
      if (errno == EINTR) continue;
      ::close(rfd);
      return WalStatus::kIoError;
    }
    if (n == 0) break;
    total_bytes += static_cast<std::uint64_t>(n);

    protocol::ParseResult r = parser.feed(std::string_view(chunk.data(), static_cast<std::size_t>(n)));
    if (r.status != protocol::ParseStatus::kOk) {
      // A truncated tail can only ever look INCOMPLETE, never malformed —
      // so a parse error means damage before the end of the file.
      corrupt = true;
      break;
    }
    for (const auto& cmd : r.commands) {
      fn(cmd);
      good_bytes += encode(cmd).size();
    }
  }
  ::close(rfd);

  if (corrupt) {
    logging::error("wal %s is corrupt at byte %llu — refusing to guess",
                   opts_.path.c_str(), static_cast<unsigned long long>(good_bytes));
    return WalStatus::kCorrupt;
  }

  // Torn final record: the crash landed mid-append. Expected, not an error —
  // cut it off so the next append starts on a record boundary.
  if (good_bytes < total_bytes) {
    logging::warn("wal tail torn: dropping %llu trailing byte(s)",
                  static_cast<unsigned long long>(total_bytes - good_bytes));
    if (::truncate(opts_.path.c_str(), static_cast<off_t>(good_bytes)) != 0) {
      logging::error("cannot truncate torn wal: %s", std::strerror(errno));
      return WalStatus::kIoError;
    }
  }
  return WalStatus::kOk;
}

WalStatus Wal::rewrite(const std::function<bool(const std::string& tmp_path)>& write_snapshot) {
  // A snapshot and WAL need a shared recovery boundary. Renaming the new
  // snapshot before truncating the old WAL can replay INCR/LPUSH twice.
  // Refuse compaction without touching either file until that format exists.
  (void)write_snapshot;
  return WalStatus::kNotImplemented;
}

// ==== END CHECKPOINT 4 ====

}  // namespace hermit::persist
