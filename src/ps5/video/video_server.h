// SPDX-License-Identifier: GPL-3.0-or-later
//
// Video overlay server of the UI process. Each WebProcess media player in
// overlay mode connects here (protocol: webkit-port/media/ffmpeg/
// FFmpegVideoOverlayWire.h), reports where its video box is in its page's
// view, and announces every frame it presents. The server keeps, per player,
// the newest frame scaled to that box, ready for the compositor, and the
// view-coordinate damage the compositor must recompose.
//
// One thread polls the listening socket and every client: it maps the
// clients' shared-memory segments, copies announced frames out of them (or
// receives them inline), scales them (display/scale.h) and swaps the result
// in under the frames lock. The compositor holds that lock only while it
// composes (Frames below).
//
// A player may also send its compressed video instead of pixels (remote
// decoding, PROSPEROWEB_VIDEO_DECODE=ui). With a DecoderFactory configured
// the server then runs an HwStream for that connection (hwdec_stream.h): its
// own threads decode, convert and hand the picture the player shows to the
// same scaling and swap-in path.
//
// Those pictures carry a pts, and each gets a target refresh of the display
// (video_cadence.h): it waits, scaled, in the player's queue until pace()
// says the compositor should compose it for that refresh.
#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "damage_region.h"
#include "hwdec_stream.h"
#include "scale.h"
#include "video_cadence.h"

namespace prosperoweb::video {

struct ServerOptions {
  int port = 17773;  // 0 = any free port (tests)
  display::ScaleFilter filter = display::ScaleFilter::Bilinear;
  // Called on the server thread whenever there is something new to compose
  // (a frame, a moved or hidden player). Must be thread-safe and quick.
  std::function<void()> on_update;
  // Log interval of the statistics line (0 = never).
  int stats_interval_ms = 5000;
  // Remote decoding: makes a decoder for a stream-open (empty: every stream
  // is refused and the players decode themselves).
  DecoderFactory decoder_factory;
  // Streams decoded at the same time; more are refused.
  int max_decode_streams = 2;
  // Show remotely decoded frames on the refresh their pts asks for; false:
  // as soon as they are ready.
  bool cadence = true;
  // When true, start() keeps running even if listen() is refused (the Media
  // application-category sandbox forbids it, console run 34): the server then
  // serves only players adopted through add_control_fd().
  bool listen_optional = false;
};

// The identity of a page: its WebProcess and the page's WebCore identifier.
struct PageKey {
  std::uint32_t pid = 0;
  std::uint64_t page = 0;
  friend bool operator==(const PageKey&, const PageKey&) = default;
};

class VideoServer {
 public:
  explicit VideoServer(ServerOptions options);
  ~VideoServer();
  VideoServer(const VideoServer&) = delete;
  VideoServer& operator=(const VideoServer&) = delete;

  // Binds 127.0.0.1:port and starts the thread. False if it cannot listen,
  // unless ServerOptions::listen_optional is set (then the thread still
  // starts and serves only control-socket players).
  bool start();
  void stop();
  int port() const { return port_; }
  // Whether listen() succeeded (false under the media-category sandbox).
  bool listening() const { return listening_; }

  // Adopts an inherited AF_UNIX control socket (one per WebProcess): the
  // server polls it and, for every stream descriptor a player passes over it
  // (FFmpegMediaControl.h), takes on a new player exactly as an accept()
  // would. Thread-safe; takes ownership of `fd`.
  void add_control_fd(int fd);

  struct Layer {
    display::Rect view_rect;  // the video box in the page's view coordinates
    const std::uint32_t* pixels = nullptr;  // view_rect.w x view_rect.h ARGB32
    int stride = 0;
    std::uint32_t player_key = 0;
  };

  // The frames of the visible players of one page, locked for reading while
  // this object lives (the server thread waits to swap in newer frames).
  class Frames {
   public:
    const std::vector<Layer>& layers() const { return layers_; }
    // Frames swapped in since the previous acquire() (for the statistics).
    std::uint32_t new_frames() const { return new_frames_; }

   private:
    friend class VideoServer;
    std::unique_lock<std::mutex> lock_;
    std::vector<Layer> layers_;
    std::uint32_t new_frames_ = 0;
  };
  Frames acquire(const PageKey& page);

  // View-coordinate rects of `page` to recompose since the previous call
  // (frames, moves, hides). Damage of other pages is dropped: the
  // compositor repaints everything when the active page changes.
  std::vector<display::Rect> take_damage(const PageKey& page);

  // What the compositor does about scheduled frames now. Call it before
  // take_damage() on every pass; times are steady-clock microseconds.
  struct Pace {
    // A due frame was swapped in (its damage is pending): compose it and
    // submit the flip no earlier than not_before_us (0: at once).
    std::optional<std::int64_t> target;
    std::int64_t not_before_us = 0;
    // Call again at this time (0: nothing is waiting).
    std::int64_t wake_us = 0;
    // Do not flip without a video frame now: it would push the next one off
    // its refresh. The damage stays pending and joins that frame's flip.
    bool hold_page = false;
  };
  // `can_compose`: a frame composed now would be flipped (the presenter is
  // free). Otherwise due frames stay queued.
  Pace pace(const PageKey& page, std::int64_t now_us, bool can_compose);

  // The display's refresh rate as its mode says.
  void set_refresh_hz(double hz);
  // A flip completed at `done_us`. `video`: it brought a new video frame,
  // for refresh `target` when that was scheduled. Any thread.
  void note_flip(std::int64_t done_us, bool video, std::optional<std::int64_t> target);

  std::size_t player_count();
  // Remotely decoded streams running now.
  int decode_stream_count() const { return decode_streams_.load(); }

 private:
  struct Connection;
  struct Player {
    std::uint32_t key = 0;
    std::uint32_t pid = 0;
    std::uint32_t player = 0;
    std::uint64_t page = 0;
    display::Rect rect;
    bool visible = false;
    bool fullscreen = false;
    std::vector<std::uint32_t> front;  // rect.w x rect.h, valid when has_frame
    int front_w = 0;
    int front_h = 0;
    bool has_frame = false;
    std::uint32_t new_frames = 0;
    // Scaled frames waiting for their refresh, in order.
    struct Queued {
      std::vector<std::uint32_t> pixels;  // rect.w x rect.h
      std::int64_t target = 0;
      unsigned epoch = 0;  // of the refresh numbers (VblankClock::epoch)
    };
    std::deque<Queued> queue;
    std::vector<std::vector<std::uint32_t>> spare;  // buffers to reuse
    VideoCadence cadence;
    // A frame of `serial` was shown or queued since the last clear, the
    // newest with last_pts_us.
    bool primed = false;
    std::uint32_t serial = 0;
    double last_pts_us = 0;
  };
  // A remotely decoded frame's place in time.
  struct Timing {
    std::uint32_t serial = 0;
    double pts_us = 0;
  };

  void run();
  void accept_clients();
  void service_control_fds();
  // Sets up `fd` as a new player connection (non-blocking, NODELAY, 4 MiB
  // receive buffer) and adds it to connections_. Server thread only.
  void adopt_fd(int fd);
  bool service(Connection& c);
  bool handle_message(Connection& c);
  bool map_segment(Connection& c, const std::string& name, bool named, std::uint32_t slots,
                   std::uint32_t slot_bytes, int& error);
  void unmap_segment(Connection& c);
  // Scales the connection's current source frame to its player's rect and
  // swaps it in. `fresh`: a new frame (not a rescale).
  void render(Connection& c, bool fresh);
  // The same for any source (also from a stream's present thread). False
  // when nothing was drawn. `drawn_rect`: where it went (when drawn).
  bool render_frame(std::uint32_t key, const display::ImageView& src,
                    std::vector<std::uint32_t>& back, std::vector<std::uint32_t>& scratch,
                    bool fresh, double* scale_ms, display::Rect* drawn_rect = nullptr,
                    const Timing* timing = nullptr);
  // Queues `back` for its refresh. False: show it at once.
  bool enqueue_locked(Player& p, std::vector<std::uint32_t>& back, const Timing& timing,
                      std::int64_t now_us);
  // Swaps the oldest queued frame in.
  void promote_locked(Player& p);
  static void recycle_locked(Player& p, std::vector<std::uint32_t>&& pixels);
  static void clear_queue_locked(Player& p);
  VblankClock vblank();
  void count_skipped(std::uint32_t frames);
  void log_cadence();
  // Sends a complete message to the client (any thread).
  bool send_message(Connection& c, const std::vector<std::uint8_t>& bytes);
  bool handle_stream_message(Connection& c);
  void open_stream(Connection& c);
  void close_stream(Connection& c, const char* why);
  void close_connection(Connection& c, const char* why);
  void add_damage_locked(const Player& p);
  void log_stats();

  ServerOptions options_;
  int listen_fd_ = -1;
  bool listening_ = false;
  bool logged_socket_mode_ = false;  // the client socket mode is logged once
  int port_ = 0;
  std::atomic<bool> stop_{false};
  std::thread thread_;
  std::vector<std::unique_ptr<Connection>> connections_;  // server thread only
  std::vector<int> control_fds_;  // server thread only: active control sockets
  std::mutex control_mu_;
  std::vector<int> pending_control_fds_;  // control_mu_: handed in by add_control_fd
  std::uint32_t next_key_ = 1;
  std::atomic<int> decode_streams_{0};

  std::mutex lock_;  // players_, damage_
  std::map<std::uint32_t, Player> players_;
  struct Damage {
    PageKey page;
    display::Rect rect;
  };
  std::vector<Damage> damage_;

  std::mutex timing_mu_;  // the four below; taken after lock_ when both are
  VblankClock vblank_;
  CadenceStats cadence_stats_;
  std::uint32_t skipped_ = 0;
  bool logged_fast_refresh_ = false;

  // Statistics (server thread).
  struct Stats {
    std::uint32_t received = 0;
    std::uint32_t rendered = 0;
    std::uint32_t torn = 0;
    double scale_ms = 0;
    double scale_max_ms = 0;
    std::uint64_t tcp_bytes = 0;
    int src_w = 0, src_h = 0, dst_w = 0, dst_h = 0;
  } stats_;
  std::int64_t stats_start_ms_ = 0;
};

}  // namespace prosperoweb::video
