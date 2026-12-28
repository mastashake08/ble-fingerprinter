#pragma once
// ---------------------------------------------------------------------------
// lxmf.h — the subset of LXMF (the messaging format used by Sideband, NomadNet
// and MeshChat) this node needs: single-packet "opportunistic" messages and
// the lxmf.delivery announce. Wire format, as in LXMF/LXMessage.py:
//
//   message  = dest_hash(16) | source_hash(16) | signature(64) | payload
//   payload  = msgpack [timestamp(float64), title(bin), content(bin), fields(map) (, stamp)]
//   hashed   = dest_hash | source_hash | payload-without-stamp
//   msg_hash = SHA-256(hashed)
//   signature = Ed25519(sender, hashed | msg_hash)
//
// Opportunistic delivery sends the message without dest_hash (the packet's
// destination implies it), encrypted to the recipient's lxmf.delivery
// destination in one Reticulum packet.
//
// Announce app_data = msgpack [display_name(bin), stamp_cost(nil)].
// No stamps are required from senders and none are generated.
// ---------------------------------------------------------------------------
#include <microReticulum.h>
#include <string>

namespace Lxmf {

static constexpr size_t HASH_LEN = 16;
static constexpr size_t SIG_LEN  = 64;

struct Message {
  RNS::Bytes  source;        // sender's lxmf.delivery hash (16 bytes)
  RNS::Bytes  signature;     // 64 bytes
  RNS::Bytes  signedPart;    // hashed | msg_hash: what the signature covers
  double      timestamp = 0;
  std::string title;
  std::string content;
};

// Parse the data of an opportunistic packet received on `ownHash`.
bool unpackOpportunistic(const RNS::Bytes& ownHash, const RNS::Bytes& data, Message& out);

// True if `m` was signed by `sender` (its public identity).
bool verify(const Message& m, const RNS::Identity& sender);

// Packet data for an opportunistic message from `self` (own lxmf.delivery
// hash `selfHash`) to the destination `destHash`.
RNS::Bytes packOpportunistic(const RNS::Identity& self, const RNS::Bytes& selfHash,
                             const RNS::Bytes& destHash, const std::string& title,
                             const std::string& content, double timestamp);

RNS::Bytes  announceAppData(const char* displayName);
std::string displayNameFromAppData(const RNS::Bytes& appData);   // "" if none

}  // namespace Lxmf
