#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

#include "protocol/resp_parser.h"

namespace hermit::persist {

// No implicit durability policy: config refuses to
// pick one silently ("--wal requires an explicit --fsync=...").
enum class FsyncPolicy { kAlways, kEverySec, kNo };

enum class WalStatus {
  kOk,
  kIoError,
  kCorrupt,         // replay: irrecoverable damage BEFORE the final record
  kNotImplemented,  // stub — CHECKPOINT 4 pending
};

// ============================= CHECKPOINT 4 =================================
// Write-ahead log.
//
// CONTRACT
//  - append(cmd): serialize the mutating command in RESP array encoding
//    (reuse resp_writer — the WAL format IS the wire format, so replay can
//    share the parser you wrote in CP1) and append to the log file. When the
//    append happens relative to the client reply — post-validation
//    pre-reply, or post-reply — is YOUR trade-off to reason about; document
//    it in DECISIONS.md under DECISION-2's durability analysis.
//  - fsync per policy: kAlways = every append; kEverySec = tick_fsync()
//    (called from the event-loop tick) syncs at most once per second;
//    kNo = leave it to the kernel.
//  - replay(fn): stream the log from the start, invoking fn per command.
//    A TORN FINAL RECORD (crash mid-append) is NOT corruption: stop there,
//    truncate the tail, return kOk. Damage before the final record is
//    kCorrupt.
//  - rewrite: currently unavailable (kNotImplemented), with no file changes.
//    Compaction requires a snapshot/WAL recovery boundary before it is safe.
//  - Boot sequence (wired in main() at M5): load snapshot, then replay WAL
//    tail on top.
// ============================================================================
class Wal {
 public:
  struct Options {
    std::string path;
    FsyncPolicy policy;
  };

  explicit Wal(Options opts);
  ~Wal();
  Wal(const Wal&) = delete;
  Wal& operator=(const Wal&) = delete;

  WalStatus open_for_append();
  // Writes through (and syncs, under kAlways) unless group commit is enabled,
  // in which case the record is only buffered until the next commit().
  WalStatus append(const protocol::Command& cmd);

  // GROUP COMMIT. One fsync per command makes the disk the limit: every client
  // waits for every other client's flush. Buffering a whole epoll batch and
  // flushing it once keeps the same promise for a fraction of the syncs,
  // provided the caller holds the batch's replies until commit() returns kOk.
  // Call before serving traffic; not switchable afterwards.
  void enable_group_commit() { group_commit_ = true; }
  // Makes every record appended before this call as durable as the policy asks
  // (written, plus fsynced under kAlways). Safe from any thread and must be
  // called WITHOUT the keyspace lock: one thread flushes for all the waiters,
  // while the others keep executing commands. After a failure it never
  // succeeds again for records that were not already committed.
  WalStatus commit();
  // Drives kEverySec from the event-loop tick; no-op under other policies.
  WalStatus tick_fsync(int64_t now_ms);
  WalStatus replay(const std::function<void(const protocol::Command&)>& fn);
  WalStatus rewrite(const std::function<bool(const std::string& tmp_path)>& write_snapshot);

  // Encodes one command in the on-disk (== on-wire) RESP array form. Public
  // because replay's truncation point is computed by re-encoding what parsed
  // cleanly, and the crash tests assert against these exact bytes.
  static std::string encode(const protocol::Command& cmd);

 private:
  // ORDERING (the key trade-off): append+fsync happen AFTER
  // the command mutates memory but BEFORE its reply reaches the client. So
  // under --fsync=always an ACK is a durability promise: the record is on the
  // platter before the client can observe the write. The cost is one flush in
  // the client's critical path. Logging after the reply would be faster and
  // would make the ACK a lie — a crash in that window loses a write the client
  // was told had succeeded. Full crash-window analysis in DECISIONS.md.
  //
  // The log is a bare RESP stream: no per-record checksum, no length prefix.
  // That is a deliberate limit — it detects a TORN tail (the record simply
  // does not parse) but not BIT ROT in the middle of the file, which would
  // replay as a valid-looking command. A CRC32 per record is the fix; it is
  // in "What I'd build next", not here.
  std::string dir() const;
  std::string snapshot_path() const;
  WalStatus fsync_now();  // caller holds commit_mu_

  Options opts_;
  int fd_ = -1;                // append fd; -1 until open_for_append()
  bool group_commit_ = false;

  // Lock order: commit_mu_ before buf_mu_. Appenders only ever take buf_mu_, so
  // a slow fsync never blocks command execution.
  std::mutex buf_mu_;                    // guards pending_
  std::string pending_;                  // encoded, not yet written
  std::atomic<std::uint64_t> appended_{0};   // records handed to append()

  std::mutex commit_mu_;                 // guards the file and the fields below
  std::string writing_;                  // the batch being flushed
  std::atomic<std::uint64_t> committed_{0};  // records known durable per policy
  int64_t last_fsync_ms_ = 0;            // kEverySec bookkeeping
  bool dirty_ = false;                   // bytes written since the last fsync
  bool failed_ = false;                  // latched: the file's tail is unknown
  // ==== END CHECKPOINT 4 ====
};

}  // namespace hermit::persist
