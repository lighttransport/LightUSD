// SPDX-License-Identifier: Apache-2.0
// lusdview - WebSocket image-streaming server. Streams encoded frames (JPEG/QOI/
// PNG) of the full window (incl. ImGui) to a browser over /stream, serves a small
// HTML/JS viewer at /, and receives camera navigation input from the browser.
// Independent civetweb context (own port) so it coexists with the MCP server.
#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <deque>
#include <memory>
#include <unordered_map>
#include <string>
#include <vector>

struct mg_context;
struct mg_connection;

namespace lusdview {

// One input event from a browser client. Raw mouse/keyboard events are injected
// into ImGui (so its widgets are clickable) and, when ImGui isn't capturing the
// mouse, drive the camera. Applied on the main thread via App::applyNavCommand().
struct StreamNav {
  enum Type {
    MouseMove,    // x,y (image-space cursor)
    MouseButton,  // button (DOM 0=L,1=M,2=R), down, x,y, modifiers
    Wheel,        // wheel delta, x,y
    Key,          // str = key name, down
    Load,         // str = USD path (server-side path or saved upload)
    Resize,       // w,h
    Codec         // str = "jpeg" | "qoi" | "png"
  } type{MouseMove};
  float x{0.f}, y{0.f};   // image-space cursor
  int button{0};          // DOM button: 0=left, 1=middle, 2=right
  bool down{false};       // MouseButton / Key press(true) vs release(false)
  bool shift{false}, ctrl{false}, alt{false};  // modifier state
  float wheel{0.f};       // Wheel delta (>0 = scroll up / zoom in)
  std::string str;        // Key name / Load path / Codec name
  int w{0}, h{0};         // Resize
};

class StreamServer {
 public:
  ~StreamServer();

  // Start the WebSocket/HTTP server on `port`. Returns false on bind failure.
  bool start(int port);
  void stop();
  bool running() const { return ctx_ != nullptr; }

  int clientCount();
  // Broadcast one encoded image frame (binary) to all connected clients.
  void pushFrame(const uint8_t* data, size_t len, int width, int height, double time);
  // Snapshot of the most recently submitted browser review, for local MCP.
  std::string annotation(std::vector<uint8_t>* pixels);
  // Drain queued browser input events (call on the main thread each frame).
  std::vector<StreamNav> takeInput();
  // Enqueue an input event (used by the HTTP upload handler to trigger a load).
  void enqueue(const StreamNav& cmd);

  // civetweb callbacks (cbdata = this).
  static int wsConnect(const mg_connection*, void*);
  static void wsReady(mg_connection*, void*);
  static int wsData(mg_connection*, int bits, char* data, size_t len, void*);
  static void wsClose(const mg_connection*, void*);
  static int httpHandler(mg_connection*, void*);    // serves the "/" viewer page
  static int uploadHandler(mg_connection*, void*);  // POST /upload -> save + load

 private:
  struct Frame {
    uint64_t id;
    int width, height;
    double time;
    std::vector<uint8_t> bytes;
  };
  using FramePtr = std::shared_ptr<const Frame>;
  bool viewOnly_{false}, review_{false};
  std::string peer_, origin_;
  std::string socketAuth_, bearerAuth_;
  bool authorized(const mg_connection* conn) const;
  bool allowed(const mg_connection* conn) const;
  // Frame history and submissions are independent of the socket write lock.
  std::mutex reviewMu_;
  uint64_t serial_{0}, revision_{0};
  std::deque<FramePtr> recent_;
  std::unordered_map<const mg_connection*, FramePtr> frozen_;
  FramePtr submitted_;
  std::string report_;
  mg_context* ctx_{nullptr};
  std::mutex connMu_;
  std::vector<mg_connection*> conns_;
  std::mutex inMu_;
  std::vector<StreamNav> input_;
};

}  // namespace lusdview
