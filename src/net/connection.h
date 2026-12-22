#pragma once
// Per-connection state.
// The CP2 event loop owns a map fd -> Connection; it recv()s into a scratch
// buffer, feeds the parser, and queues replies here.

#include <cstddef>
#include <string>
#include <string_view>

#include "protocol/resp_parser.h"

namespace hermit::net {

class Connection {
 public:
  Connection(int fd, std::size_t max_frame_bytes);
  ~Connection();  // closes the fd
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  int fd() const { return fd_; }
  protocol::RespParser& parser() { return parser_; }

  // Reply bytes waiting for the kernel send buffer. The CP2 loop flushes this
  // on writable events; wants_write() drives EPOLLOUT registration.
  void queue_reply(std::string_view bytes) {
    outbuf_.append(bytes.data(), bytes.size());
    ++held_replies_;
  }
  std::string& outbuf() { return outbuf_; }
  bool wants_write() const { return !outbuf_.empty(); }
  // Drop the first n flushed bytes (after a successful/short send()).
  void consume_outbuf(std::size_t n) { outbuf_.erase(0, n); }

  // Replies queued between hold_replies() and release_replies() must not reach
  // the socket: the commands behind them are not durable yet.
  void hold_replies() {
    if (holding_) return;
    holding_ = true;
    held_from_ = outbuf_.size();
    held_replies_ = 0;
  }
  bool holding() const { return holding_; }
  void release_replies() { holding_ = false; }
  // The commit failed: answer every held command with `error` instead, so a
  // pipelining client still gets one reply per request.
  void replace_held_replies(std::string_view error) {
    outbuf_.resize(held_from_);
    for (std::size_t i = held_replies_; i > 0; --i) outbuf_.append(error.data(), error.size());
    holding_ = false;
  }

  // Set after a protocol error reply is queued: flush, then close.
  void mark_close_after_flush() { close_after_flush_ = true; }
  bool close_after_flush() const { return close_after_flush_; }

 private:
  int fd_;
  protocol::RespParser parser_;
  std::string outbuf_;
  bool close_after_flush_ = false;
  bool holding_ = false;
  std::size_t held_from_ = 0;     // outbuf_ size when the hold began
  std::size_t held_replies_ = 0;  // replies queued since then
};

}  // namespace hermit::net
