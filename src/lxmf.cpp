// ---------------------------------------------------------------------------
// lxmf.cpp — see lxmf.h. Includes a tiny MessagePack reader/writer covering
// exactly the types LXMF uses here.
// ---------------------------------------------------------------------------
#include "board.h"
#if HAS_LORA
#include "lxmf.h"
#include <string.h>

using RNS::Bytes;

// ===========================================================================
// MessagePack
// ===========================================================================
namespace {

struct Reader {
  const uint8_t* p;
  size_t n, i = 0;
  bool ok = true;

  Reader(const uint8_t* data, size_t len) : p(data), n(len) {}
  bool need(size_t k) { if (i + k > n) ok = false; return ok; }
  uint8_t u8() { return need(1) ? p[i++] : 0; }
  uint64_t be(size_t k) { uint64_t v = 0; if (!need(k)) return 0; for (size_t j = 0; j < k; ++j) v = (v << 8) | p[i++]; return v; }

  // Array header: returns element count, or -1 if not an array.
  int arrayLen() {
    uint8_t b = u8();
    if ((b & 0xF0) == 0x90) return b & 0x0F;
    if (b == 0xDC) return (int)be(2);
    if (b == 0xDD) return (int)be(4);
    ok = false; return -1;
  }

  // bin or str -> std::string
  bool blob(std::string& out) {
    uint8_t b = u8();
    size_t len;
    if      ((b & 0xE0) == 0xA0) len = b & 0x1F;
    else if (b == 0xD9 || b == 0xC4) len = be(1);
    else if (b == 0xDA || b == 0xC5) len = be(2);
    else if (b == 0xDB || b == 0xC6) len = be(4);
    else if (b == 0xC0) { out.clear(); return true; }   // nil
    else { ok = false; return false; }
    if (!need(len)) return false;
    out.assign((const char*)p + i, len);
    i += len;
    return true;
  }

  // float64 / float32 / any int -> double
  bool number(double& out) {
    uint8_t b = u8();
    if (b == 0xCB) { uint64_t v = be(8); double d; memcpy(&d, &v, 8); out = d; return ok; }
    if (b == 0xCA) { uint32_t v = (uint32_t)be(4); float f; memcpy(&f, &v, 4); out = f; return ok; }
    if (b <= 0x7F) { out = b; return true; }
    if (b >= 0xE0) { out = (int8_t)b; return true; }
    if (b >= 0xCC && b <= 0xCF) { out = (double)be(1u << (b - 0xCC)); return ok; }
    if (b >= 0xD0 && b <= 0xD3) {
      size_t k = 1u << (b - 0xD0);
      uint64_t v = be(k);
      int64_t s = (int64_t)(v << (64 - 8 * k)) >> (64 - 8 * k);
      out = (double)s; return ok;
    }
    ok = false; return false;
  }

  // Skip one complete value of any type.
  bool skip(int depth = 0) {
    if (depth > 8) { ok = false; return false; }
    uint8_t b = u8();
    if (!ok) return false;
    size_t len = 0, items = 0;
    if (b <= 0x7F || b >= 0xE0 || b == 0xC0 || b == 0xC2 || b == 0xC3) return true;
    if ((b & 0xE0) == 0xA0) len = b & 0x1F;
    else if ((b & 0xF0) == 0x90) items = b & 0x0F;
    else if ((b & 0xF0) == 0x80) items = (b & 0x0F) * 2;
    else switch (b) {
      case 0xC4: case 0xD9: len = be(1); break;
      case 0xC5: case 0xDA: len = be(2); break;
      case 0xC6: case 0xDB: len = be(4); break;
      case 0xCA: len = 4; break;  case 0xCB: len = 8; break;
      case 0xCC: case 0xD0: len = 1; break;  case 0xCD: case 0xD1: len = 2; break;
      case 0xCE: case 0xD2: len = 4; break;  case 0xCF: case 0xD3: len = 8; break;
      case 0xD4: len = 2; break;  case 0xD5: len = 3; break;  case 0xD6: len = 5; break;
      case 0xD7: len = 9; break;  case 0xD8: len = 17; break;
      case 0xC7: len = be(1) + 1; break;  case 0xC8: len = be(2) + 1; break;  case 0xC9: len = be(4) + 1; break;
      case 0xDC: items = be(2); break;  case 0xDD: items = be(4); break;
      case 0xDE: items = be(2) * 2; break;  case 0xDF: items = be(4) * 2; break;
      default: ok = false; return false;
    }
    if (len) { if (!need(len)) return false; i += len; }
    for (size_t k = 0; k < items && ok; ++k) skip(depth + 1);
    return ok;
  }
};

void putBin(Bytes& b, const std::string& s) {
  size_t n = s.size();
  if (n < 256)        { b.append((uint8_t)0xC4); b.append((uint8_t)n); }
  else                { b.append((uint8_t)0xC5); b.append((uint8_t)(n >> 8)); b.append((uint8_t)n); }
  b.append((const uint8_t*)s.data(), n);
}

void putFloat64(Bytes& b, double d) {
  uint64_t v; memcpy(&v, &d, 8);
  b.append((uint8_t)0xCB);
  for (int i = 7; i >= 0; --i) b.append((uint8_t)(v >> (8 * i)));
}

}  // namespace

// ===========================================================================
namespace Lxmf {

bool unpackOpportunistic(const Bytes& ownHash, const Bytes& data, Message& out) {
  if (data.size() < HASH_LEN + SIG_LEN + 4 || ownHash.size() != HASH_LEN) return false;
  out.source    = data.left(HASH_LEN);
  out.signature = data.mid(HASH_LEN, SIG_LEN);
  const uint8_t* payload = data.data() + HASH_LEN + SIG_LEN;
  size_t plen = data.size() - HASH_LEN - SIG_LEN;

  Reader r(payload, plen);
  int count = r.arrayLen();
  if (!r.ok || count < 4) return false;
  size_t start = r.i;                       // first element
  if (!r.number(out.timestamp)) return false;
  if (!r.blob(out.title)) return false;
  if (!r.blob(out.content)) return false;
  if (!r.skip()) return false;              // fields map (ignored)
  size_t end4 = r.i;                        // end of the 4th element

  // The signature covers the payload WITHOUT the stamp (5th element), i.e.
  // re-packed as a 4-element array with the original element encodings.
  Bytes hashed;
  hashed.append(ownHash);
  hashed.append(out.source);
  if (count == 4) {
    hashed.append(payload, plen);
  } else {
    hashed.append((uint8_t)0x94);
    hashed.append(payload + start, end4 - start);
  }
  Bytes msgHash = RNS::Identity::full_hash(hashed);
  out.signedPart = hashed;
  out.signedPart.append(msgHash);
  return true;
}

bool verify(const Message& m, const RNS::Identity& sender) {
  if (!sender) return false;
  try { return sender.validate(m.signature, m.signedPart); }
  catch (...) { return false; }
}

Bytes packOpportunistic(const RNS::Identity& self, const Bytes& selfHash, const Bytes& destHash,
                        const std::string& title, const std::string& content, double timestamp) {
  Bytes payload;
  payload.append((uint8_t)0x94);
  putFloat64(payload, timestamp);
  putBin(payload, title);
  putBin(payload, content);
  payload.append((uint8_t)0x80);            // empty fields map

  Bytes hashed;
  hashed.append(destHash);
  hashed.append(selfHash);
  hashed.append(payload);
  Bytes signedPart = hashed;
  signedPart.append(RNS::Identity::full_hash(hashed));
  Bytes signature = self.sign(signedPart);

  Bytes out;
  out.append(selfHash);
  out.append(signature);
  out.append(payload);
  return out;
}

Bytes announceAppData(const char* displayName) {
  Bytes b;
  b.append((uint8_t)0x92);
  putBin(b, displayName ? displayName : "");
  b.append((uint8_t)0xC0);                  // stamp_cost = nil (no stamps required)
  return b;
}

std::string displayNameFromAppData(const Bytes& app) {
  if (app.empty()) return "";
  uint8_t b0 = app.data()[0];
  if ((b0 >= 0x90 && b0 <= 0x9F) || b0 == 0xDC) {
    Reader r(app.data(), app.size());
    std::string name;
    if (r.arrayLen() >= 1 && r.blob(name)) return name;
    return "";
  }
  return app.toString();                    // legacy: raw UTF-8 name
}

}  // namespace Lxmf
#endif  // HAS_LORA
