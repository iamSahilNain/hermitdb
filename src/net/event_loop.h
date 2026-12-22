#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "net/connection.h"
#include "net/listener.h"
#include "protocol/resp_parser.h"
#include "util/config.h"

namespace hermit::net {

enum class LoopStatus {
  kStopped,         // clean shutdown via stop()
  kFatalError,      // unrecoverable (epoll_create failed, ...)
  kNotImplemented,  // stub — CHECKPOINT 2 pending
};

// ============================= CHECKPOINT 2 =================================
// Single-threaded epoll reactor.
// DECISION-1 pending: level-triggered vs edge-triggered — resolve in
// DECISIONS.md before implementing; the choice changes the drain loops below.
//
// CONTRACT
//  - run() blocks: epoll_wait -> dispatch, until stop() or fatal error.
//  - Listener readable  => accept in a loop until EAGAIN; each new fd gets a
//    Connection (nonblocking, done by Listener::accept_client) and is
//    registered for readability. Enforce cfg.max_clients.
//  - Connection readable => recv until EAGAIN (or per LT policy), feed bytes
//    to conn.parser(), execute each complete command via handler_, queue the
//    reply. kProtocolError => queue error reply, flush, close.
//  - Writes: try to send immediately; on a short write / EAGAIN, keep the
//    remainder in conn.outbuf() and register EPOLLOUT; deregister EPOLLOUT
//    once drained (a slow reader must never block other clients — see the
//    integration test).
//  - recv()==0 (peer close) and ECONNRESET => destroy the Connection.
//  - Tick callbacks (add_tick) fire ~every interval_ms from inside the loop
//    (epoll_wait timeout is the natural mechanism). They drive CP3 active
//    expiry and CP4 everysec fsync — no extra threads in single-thread mode.
//  - stop() may be called from inside a handler (SHUTDOWN command).
// ============================================================================
class EventLoop {
 public:
  // Executes one parsed command; returns the RESP-encoded reply bytes.
  using CommandHandler = std::function<std::string(const protocol::Command&)>;
  using TickFn = std::function<void()>;
  // Makes the batch just executed durable. Returns false if it could not.
  using CommitFn = std::function<bool()>;

  EventLoop(Listener& listener, const Config& cfg);
  ~EventLoop();
  EventLoop(const EventLoop&) = delete;
  EventLoop& operator=(const EventLoop&) = delete;

  void set_handler(CommandHandler handler) { handler_ = std::move(handler); }
  void add_tick(TickFn fn, int64_t interval_ms) { ticks_.emplace_back(std::move(fn), interval_ms); }

  // With a commit function set, the replies of one epoll batch are held until
  // it returns, then sent together (group commit). Without one, each
  // connection is answered as soon as its commands have run.
  void set_commit(CommitFn commit) { commit_ = std::move(commit); }

  LoopStatus run();
  void stop() { stop_requested_ = true; }

 private:
  // DECISION-1 resolved: LEVEL-TRIGGERED. See DECISIONS.md — the short version
  // is that LT lets a partial drain re-fire instead of hanging the connection,
  // which is the failure mode that actually bites, and it is what Redis's own
  // ae_epoll.c uses. The fds are nonblocking anyway, so the drain loops below
  // are written as if they were ET; LT is the safety net, not the design.
  struct Tick {
    TickFn fn;
    int64_t interval_ms;
    int64_t next_due_ms;
  };

  bool register_fd(int fd, uint32_t events);
  bool modify_fd(int fd, uint32_t events);
  void accept_new_clients();
  // Returns false if the connection was destroyed — the caller must not touch
  // it again (the reference is dangling once conns_ drops the owner).
  bool handle_readable(Connection& conn);
  // Pushes as much of outbuf as the kernel will take. Sets EPOLLOUT interest
  // when bytes remain. Returns false if the connection died.
  bool flush(Connection& conn);
  void hold(Connection& conn);
  void commit_and_release();
  void close_connection(int fd);
  int64_t run_due_ticks(int64_t now_ms);

  Listener& listener_;
  const Config& cfg_;
  CommandHandler handler_;
  CommitFn commit_;
  std::vector<std::pair<TickFn, int64_t>> ticks_;
  // Atomic because CP5 runs one of these per thread and a SHUTDOWN arriving on
  // any of them stops all the others. The loops notice within one epoll_wait
  // timeout; a plain bool here is a data race TSan will (correctly) flag.
  std::atomic<bool> stop_requested_{false};

  int epfd_ = -1;
  std::unordered_map<int, std::unique_ptr<Connection>> conns_;
  std::unordered_map<int, uint32_t> interest_;  // avoids redundant epoll_ctl
  std::vector<Tick> tick_state_;
  std::string scratch_;  // recv landing buffer, reused across events
  // fds closed during the current epoll_wait batch: a later event in the same
  // batch may still name one, and by then the number could belong to a fresh
  // accept. Skip those events rather than touching the wrong connection.
  std::vector<int> closed_this_batch_;
  std::vector<int> held_fds_;  // connections waiting for commit_ in this batch
  // ==== END CHECKPOINT 2 ====
};

}  // namespace hermit::net
