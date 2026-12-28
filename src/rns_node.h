#pragma once
// ---------------------------------------------------------------------------
// rns_node.h — Reticulum node over LoRa with an LXMF inbox (boards with HAS_LORA).
//
// The node has its own Reticulum identity (kept in NVS) and announces an
// lxmf.delivery destination, so it shows up as a contact in Sideband,
// NomadNet, MeshChat or any other LXMF client on the same LoRa channel.
//
//   * Commands: authorized LXMF addresses ("operators") send short text
//     commands ("help", "status", "alerts", "ignore AA:BB", ...) and get a
//     reply. Every command is signature-checked against the operator's stored
//     public key. Messages from anyone else are refused.
//   * Data out: operators with notifications on get an LXMF message for every
//     new FOLLOWING alert and every newly seen Remote ID drone, plus an
//     optional periodic status report.
//
// Incoming messages are accepted both as single packets ("opportunistic") and
// over a Reticulum link ("direct", the Sideband default). Replies are sent
// as single packets, so keep commands and replies short (RNS_MSG_MAX_CONTENT).
//
// All Reticulum work runs on one FreeRTOS task. Other tasks (dashboard,
// watch UI, serial) only post requests and read a snapshot.
// ---------------------------------------------------------------------------
#include <stdint.h>
#include <stddef.h>
#include <ArduinoJson.h>

namespace RnsNode {

void begin();                              // load settings, start the radio + Reticulum task

// Serial console: "rns", "rns announce", "rns op add <hash>", "rns op del <hash>".
// Returns true if the line was an rns command.
bool serialCommand(const char* line);

// Dashboard state (any task; takes the node's own lock briefly).
void toJson(JsonObject o);

// Requests from the dashboard / watch (any task; applied on the node task).
void requestAnnounce();
void requestAuthorize(const char* hashHex, bool on);       // add/remove an operator
void requestNotify(const char* hashHex, bool on);
void requestReport(const char* hashHex, uint16_t minutes); // 0 = off
void requestTest(const char* hashHex);                     // send a test message
void requestRadio(float freqMhz, float bwKhz, int sf, int cr, int txDbm);
void requestName(const char* displayName);
void requestAnnounceInterval(uint16_t minutes);            // 0 = only on demand
void requestEnabled(bool on);                              // radio off = no RX or TX at all

// Compact status for the watch screen.
struct Summary {
  bool     enabled, online;
  char     address[33];      // own lxmf.delivery hash (hex)
  char     name[33];
  float    freqMhz;
  uint8_t  sf;
  int8_t   txDbm;
  uint16_t operators, peers;
  uint32_t rx, tx;
  float    lastRssi, lastSnr;
  uint32_t lastRxAgoS;       // UINT32_MAX = never
  char     lastMsg[64];      // last command received (for the watch)
};
Summary summary();

}  // namespace RnsNode
