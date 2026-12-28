#pragma once

#include <stddef.h>
#include <stdint.h>

// Fixed-size, allocation-free recorder. Called only by the existing APC task.
// No networking, flash writes, credentials, keys, IVs or packet bodies.
struct ApcTraceEvent {
  uint32_t number;
  uint32_t atMs;
  uint32_t session;
  uint32_t request;
  int16_t detail;
  uint8_t kind;
  int8_t property;
};

struct ApcProtocolSnapshot {
  uint32_t sequence;
  uint32_t lastRegisterMs;
  uint32_t lastCallbackMs;
  uint32_t lastRefreshMs;
  uint32_t writeIds[6];
  uint32_t readIds[6];
  uint32_t readGenerations[6];
  int16_t registerStatus;
  uint8_t phases[6];
  uint8_t writeAttempts[6];
  uint8_t readAttempts[6];
  uint8_t targets[6];
  int8_t observed[6];
  uint8_t queuedReadMask;
  uint8_t sessionReady;
  uint8_t freshRegistration;
  uint8_t notifyDue;
};

struct ApcTraceSnapshot {
  static constexpr size_t kCapacity = 128;
  uint32_t bootId;
  uint32_t resetReason;
  uint32_t session;
  uint32_t totalEvents;
  uint32_t count;
  uint32_t head;
  uint32_t keyExchanges;
  uint32_t commandFetches;
  uint32_t authenticatedCallbacks;
  uint32_t acceptedObservations;
  uint32_t registrations;
  uint32_t lastKeyExchangeMs;
  uint32_t lastFetchMs;
  uint32_t lastAuthenticatedMs;
  uint32_t lastObservationMs;
  uint32_t lastRegistrationDurationMs;
  uint32_t maxRegistrationDurationMs;
  uint32_t maxLoopGapMs;
  uint32_t minimumFreeHeap;
  uint32_t capturedAtMs;
  uint32_t reason;
  uint32_t observationAtMs[6];
  uint8_t observationMask;
  uint8_t reserved[3];
  ApcProtocolSnapshot protocol;
  ApcTraceEvent events[kCapacity];
};

static_assert(__is_trivially_copyable(ApcTraceSnapshot), "RTC snapshot must be POD");
static_assert(sizeof(ApcTraceSnapshot) < 3500, "Keep diagnostic memory bounded");

class ApcDiagnostics {
 public:
  enum Kind : uint8_t {
    Boot = 1, RegisterStart, RegisterEnd, KeyExchange, CommandFetch,
    WriteSent, ReadSent, Observation, CallbackError, ReadRejected,
    Refresh, RetrySession, WatchdogSession, Queued, Unconfirmed,
    Pause, Resume, Cancelled, LoopDelay, Stall, Authenticated, Ignored,
    CallbackRejected, NetworkState, WriteAck, Duplicate, Checked, AlreadySet, Mismatch
  };
  enum Reason : uint32_t { NoIncident = 0, NoObservation = 1, UnconfirmedWrite = 2 };

  void begin(uint32_t bootId, uint32_t resetReason, uint32_t now, uint32_t heap) {
    data_ = {};
    data_.bootId = bootId;
    data_.resetReason = resetReason;
    data_.minimumFreeHeap = heap;
    startedAt_ = lastLoopMs_ = now;
    haveLoop_ = false;
    haveObservationSinceResume_ = false;
    record(Boot, now);
  }

  void record(Kind kind, uint32_t now, int property = -1, uint32_t request = 0,
              int detail = 0) {
    auto& event = data_.events[data_.head];
    event = {++data_.totalEvents, now, data_.session, request,
             static_cast<int16_t>(detail), static_cast<uint8_t>(kind),
             static_cast<int8_t>(property)};
    data_.head = (data_.head + 1) % ApcTraceSnapshot::kCapacity;
    if (data_.count < ApcTraceSnapshot::kCapacity) ++data_.count;
  }

  void loop(uint32_t now, uint32_t heap) {
    if (heap < data_.minimumFreeHeap) data_.minimumFreeHeap = heap;
    if (haveLoop_) {
      const uint32_t gap = now - lastLoopMs_;
      if (gap > data_.maxLoopGapMs) data_.maxLoopGapMs = gap;
      if (gap >= 250) record(LoopDelay, now, -1, gap);
    }
    lastLoopMs_ = now;
    haveLoop_ = true;
  }

  void keyExchange(uint32_t now) {
    ++data_.session;
    ++data_.keyExchanges;
    data_.lastKeyExchangeMs = now;
    record(KeyExchange, now);
  }
  void fetch(uint32_t now) {
    ++data_.commandFetches;
    data_.lastFetchMs = now;
    record(CommandFetch, now);
  }
  void authenticated(uint32_t now, uint32_t request) {
    ++data_.authenticatedCallbacks;
    data_.lastAuthenticatedMs = now;
    record(Authenticated, now, -1, request);
  }
  void observe(uint32_t now, int property, uint32_t request, uint8_t value) {
    haveObservationSinceResume_ = true;
    ++data_.acceptedObservations;
    data_.lastObservationMs = now;
    data_.observationAtMs[property] = now;
    data_.observationMask |= uint8_t(1U << property);
    record(Observation, now, property, request, value);
  }
  void registration(uint32_t now, uint32_t duration, int status) {
    ++data_.registrations;
    data_.lastRegistrationDurationMs = duration;
    if (duration > data_.maxRegistrationDurationMs) data_.maxRegistrationDurationMs = duration;
    record(RegisterEnd, now, -1, duration, status);
  }
  bool stale(uint32_t now) const {
    return now - (haveObservationSinceResume_ ? data_.lastObservationMs : startedAt_) >= 90000;
  }
  void resumed(uint32_t now) {
    // Intentional isolation must not immediately manufacture a new stall.
    startedAt_ = now;
    haveObservationSinceResume_ = false;
    data_.observationMask = 0;
    record(Resume, now);
  }
  ApcTraceSnapshot snapshot(uint32_t now, Reason reason) const {
    auto copy = data_;
    copy.capturedAtMs = now;
    copy.reason = reason;
    return copy;
  }
  const ApcTraceSnapshot& data() const { return data_; }

 private:
  ApcTraceSnapshot data_{};
  uint32_t startedAt_ = 0;
  uint32_t lastLoopMs_ = 0;
  bool haveLoop_ = false;
  bool haveObservationSinceResume_ = false;
};

// Integrity check detects uninitialized or interrupted RTC copies; not security.
inline uint32_t apcTraceChecksum(const ApcTraceSnapshot& snapshot) {
  const auto* bytes = reinterpret_cast<const uint8_t*>(&snapshot);
  uint32_t hash = 2166136261U;
  for (size_t i = 0; i < sizeof(snapshot); ++i) hash = (hash ^ bytes[i]) * 16777619U;
  return hash;
}

class ApcPause {
 public:
  static constexpr uint32_t kMaxSeconds = 900;
  bool start(uint32_t now, uint32_t seconds) {
    if (!seconds || seconds > kMaxSeconds) return false;
    active_ = true;
    started_ = now;
    duration_ = seconds * 1000U;
    return true;
  }
  bool active() const { return active_; }
  uint32_t remaining(uint32_t now) const {
    const uint32_t age = now - started_;
    return active_ && age < duration_ ? duration_ - age : 0;
  }
  bool expired(uint32_t now) const { return active_ && remaining(now) == 0; }
  void stop() { active_ = false; }
 private:
  bool active_ = false;
  uint32_t started_ = 0;
  uint32_t duration_ = 0;
};
