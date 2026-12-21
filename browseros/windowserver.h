// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

// BrowserOS windowserver: TCP commands + an RGBA surface file.
//
// Under FireDog's window (the firedog command, /usr/bin/firedog) the same
// lines go over two pipes instead of the windowserver's socket: FIREDOG_EMBED
// names the descriptors ("READ,WRITE"). The window then hands this program a
// surface inside its own window (a subsurface) and passes it the input that
// lands there, as a nested Wayland compositor does for its clients.
//
// One thread reads notices (next) while the application thread sends commands
// and presents. The reader never closes the socket: closing it under a writer
// on the other thread could hand the descriptor number to a new file in
// between, so a dead connection only turns connected() false.
class WindowServer {
 public:
  ~WindowServer();
  // appId names the application the window belongs to (Wayland's app_id,
  // X's WM_CLASS); a window manager matches it to place the window.
  bool open(int width, int height, const std::string& appId);
  bool next(std::string& line, int timeoutMs);
  // Put rows [top, top + rows) of a width x height BGRA frame (stride
  // width * 4) on the window and commit only those rows. The windowserver then
  // rereads and recomposites just that band (the commit's damage) instead of
  // the whole window.
  // If supplied, release the source lock as soon as the pixels are copied.
  bool presentRows(const uint8_t* bgra, int top, int rows,
                   std::unique_lock<std::mutex> sourceLock = {});
  bool resize(int width, int height);
  // Put text on the system clipboard (only while this window has the focus).
  bool setClipboard(const std::string& text);
  // Where text is typed (" x y width height" in the window, or empty for none).
  bool setCursor(const std::string& rectangle);
  // Ask the window manager to make the window fullscreen or not (Wayland's
  // xdg_toplevel.set_fullscreen / unset_fullscreen). The answer is a
  // configure notice whose states say whether it is fullscreen now.
  bool setFullscreen(bool on);
  // Send a line as it is (FireDog's window reads the `firedog` lines).
  bool send(const std::string& line) { return command(line); }
  // Whether this program draws inside FireDog's window (FIREDOG_EMBED).
  bool embedded() const { return output_ != socket_; }
  bool connected() const { return socket_ >= 0 && !closed_.load(std::memory_order_acquire); }
  int width = 1000;
  int height = 720;
 private:
  bool command(const std::string& text);
  // Ask for the surface and wait for it (the rest of open).
  bool request(const std::string& surface, const std::string& appId);
  void lost() { closed_.store(true, std::memory_order_release); }
  // Notices come in on socket_ and commands go out on output_: the same
  // socket, or the two pipes of FIREDOG_EMBED.
  int socket_ = -1;
  int output_ = -1;
  int surface_ = -1;
  int id_ = 0;
  std::atomic<bool> closed_{false};
  // Lines from two threads must not interleave their bytes on the socket.
  std::mutex send_;
  std::string pending_;
  // RGBA rows for presentRows, kept between frames: allocating a window-sized
  // vector per frame zeroes ~10 MB at 2240x1440 before a single row is copied.
  std::vector<uint8_t> rgba_;
  bool haveFullFrame_ = false;
};
