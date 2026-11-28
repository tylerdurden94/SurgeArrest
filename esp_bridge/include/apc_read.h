#pragma once

#include <stdint.h>

// A single explicitly requested observation. Re-keying must not renew its
// lifetime or turn idle connection maintenance into another state poll.
struct ApcRead {
  static constexpr uint32_t kLifetimeMs = 45000;
  static constexpr uint32_t kRetryMs = 6000;
  static constexpr uint8_t kMaxAttempts = 3;
  enum Progress : uint8_t { Waiting, Retry, Expired };

  bool active = false;
  bool queued = false;
  uint32_t generation = 0;
  uint32_t id = 0;
  uint32_t startedAt = 0;
  uint32_t issuedAt = 0;
  uint8_t attempts = 0;

  void request(uint32_t now, uint32_t writeGeneration = 0) {
    *this = ApcRead();
    active = queued = true;
    startedAt = now;
    generation = writeGeneration;
  }
  void finish() { active = queued = false; id = 0; }
  bool withinLifetime(uint32_t now) const {
    return active && now - startedAt < kLifetimeMs;
  }
  Progress tick(uint32_t now) {
    if (!active) return Waiting;
    if (!withinLifetime(now) || (queued && attempts >= kMaxAttempts) ||
        (id && attempts >= kMaxAttempts && now - issuedAt >= kRetryMs)) {
      finish();
      return Expired;
    }
    if (id && now - issuedAt >= kRetryMs) {
      id = 0;
      queued = true;
      return Retry;
    }
    return Waiting;
  }
  void sessionChanged() {
    if (!active) return;
    id = 0;
    queued = true;
  }
  void sent(uint32_t requestId, uint32_t now) {
    if (!queued || !withinLifetime(now) || attempts >= kMaxAttempts) return;
    queued = false;
    id = requestId;
    issuedAt = now;
    ++attempts;
  }
  bool matches(uint32_t requestId, uint32_t now) const {
    return requestId && id == requestId && withinLifetime(now);
  }
};
