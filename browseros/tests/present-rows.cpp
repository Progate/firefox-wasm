// SPDX-License-Identifier: MPL-2.0
// From browseros: c++ -std=c++17 tests/present-rows.cpp windowserver.cpp -o /tmp/present && /tmp/present
#ifdef NDEBUG
#  error "This test needs assertions enabled"
#endif
#include "../windowserver.h"
#include <array>
#include <cassert>
#include <cstdlib>
#include <unistd.h>

// Stand in for FireDog's two pipes and its surface file.
int main() {
  int notices[2], commands[2];
  assert(pipe(notices) == 0 && pipe(commands) == 0);
  auto fds = std::to_string(notices[0]) + "," + std::to_string(commands[1]);
  assert(setenv("FIREDOG_EMBED", fds.c_str(), 1) == 0);
  char path[] = "/tmp/firedog-test-XXXXXX";
  int fd = mkstemp(path);
  assert(fd >= 0);
  auto reply = std::string("surface 1 ") + path + " 5 3\n";
  assert(write(notices[1], reply.data(), reply.size()) == (ssize_t)reply.size());
  close(notices[1]);

  {
    WindowServer window;
    assert(window.open(5, 3, "test"));
    unlink(path);
    std::array<uint8_t, 60> pixels{};
    std::mutex lock;
    auto present = [&] {
      assert(window.presentRows(pixels.data(), 0, window.height, std::unique_lock<std::mutex>(lock)));
    };
    present();
    pixels[3] = 99;  // A difference in alpha alone is invisible.
    present();
    pixels[36] = 15;
    pixels[38] = 100;
    present();  // Only the last pixel in the middle row changed.
    std::array<uint8_t, 60> actual{}, expected{};
    for (size_t i = 3; i < expected.size(); i += 4) expected[i] = 255;
    expected[36] = 100;
    expected[38] = 15;
    assert(pread(fd, actual.data(), actual.size(), 0) == 60 && actual == expected);
    // An overlay and its removal must both reach the surface.
    pixels[36] = 0;
    assert(window.presentRows(pixels.data(), 1, 1));
    pixels[36] = 15;
    present();
    // Identical bytes with a different stride still need a full commit.
    assert(window.resize(3, 5));
    present();
  }
  close(fd);
  std::string log;
  char buf[128];
  while (ssize_t n = read(commands[0], buf, sizeof(buf))) {
    assert(n > 0);
    log.append(buf, n);
  }
  close(commands[0]);
  assert(log.substr(log.find("commit")) ==
         "commit 1 0 3\ncommit 1 1 1\ncommit 1 1 1\ncommit 1 1 1\ncommit 1 0 5\ndestroy 1\n");
}
