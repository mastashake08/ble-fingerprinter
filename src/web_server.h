#pragma once
// ---------------------------------------------------------------------------
// web_server.h — ESPAsyncWebServer + WebSocket (/ws) JSON state emitter.
//
// Other RF modules (Wi-Fi probe monitor, Remote ID, foxhunter) can reuse this
// server: frames carry a "t" (type) field so the dashboard can route them.
// ---------------------------------------------------------------------------
#include <Arduino.h>

namespace WebUi {
  // Registers HTTP routes, captive-portal probes, and the /ws endpoint.
  void begin();

  // Called from the broadcaster task (core 1). Neither blocks on the network:
  // frames are skipped if no client is connected or the send queue is full.
  void processCommands();       // apply queued WS commands (ignore / lock / moving mode)
  void broadcastState();        // full state frame (every WS_FRAME_PERIOD_MS)
  void broadcastLock();         // Geiger mini-frame (every WS_LOCK_PERIOD_MS while locked)
  void cleanup();               // drop dead WS clients

  bool rebootDue();             // a firmware update finished: loop() restarts the chip
  uint16_t clientCount();
  uint16_t alertCount();        // from the last state frame (drives the status LED)
}
