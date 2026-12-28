#pragma once

#include <stdint.h>

// Latest request per outlet. A fetched write may still be executing at the strip.
// An older target must never survive a newer request. Time comparisons wrap with
// millis(); the command lifetime is deliberately much shorter than its wrap.
struct ApcDelivery {
  enum Phase : uint8_t { Idle, Queued, Awaiting, Confirmed, Unconfirmed };
  static constexpr uint32_t kLifetimeMs = 45000;
  static constexpr uint32_t kAckTimeoutMs = 10000;

  Phase phase = Idle;
  uint32_t id = 0;
  uint32_t queuedAt = 0;
  uint32_t sentAt = 0;
  uint8_t target = 0;
  uint8_t attempts = 0;
  bool acknowledged = false;
  // Only a matching pre-write observation in this session can authorize a write.
  bool checked = false;

  void queue(uint32_t newId, uint8_t value, uint32_t now) {
    id = newId;
    target = value;
    queuedAt = now;
    sentAt = 0;
    attempts = 0;
    acknowledged = false;
    checked = false;
    phase = Queued;
  }

  bool pending() const { return phase == Queued || phase == Awaiting; }

  // A fetched write can take effect even when its confirmation times out.
  // Retry the observation only. Another actuation requires a new command.
  void tick(uint32_t now) {
    if (pending() && now - queuedAt >= kLifetimeMs) phase = Unconfirmed;
  }

  void sent(uint32_t now) {
    if (phase != Queued) return;
    ++attempts;
    sentAt = now;
    phase = Awaiting;
  }

  bool waitingForAck(uint32_t now) const {
    return phase == Awaiting && !acknowledged && now - sentAt < kAckTimeoutMs;
  }

  bool confirm(uint32_t requestId, uint8_t value) {
    if (id != requestId || target != value || attempts == 0 || phase != Awaiting) return false;
    phase = Confirmed;
    return true;
  }

  const char* status() const {
    switch (phase) {
      case Queued: return "queued";
      case Awaiting: return "awaiting_confirmation";
      case Confirmed: return "confirmed";
      case Unconfirmed: return "unconfirmed";
      default: return "idle";
    }
  }
};
