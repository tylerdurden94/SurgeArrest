#include "apc_diagnostics.h"
#include <assert.h>
#include <stdio.h>

int main() {
  ApcDiagnostics trace;
  trace.begin(42, 1, 0, 100000);
  assert(trace.data().count == 1);
  assert(!trace.stale(89999));
  trace.keyExchange(89999);
  assert(trace.stale(90000)); // Handshakes do not conceal missing observations.
  trace.fetch(90001);
  trace.authenticated(90002, 1);
  assert(trace.stale(90003)); // Fetch/authentication alone is not a valid reading.
  trace.observe(90004, 2, 1, 1);
  assert(!trace.stale(180003));
  assert(trace.stale(180004));
  assert(trace.data().observationMask == 4);
  assert(trace.data().observationAtMs[2] == 90004);
  assert(trace.data().acceptedObservations == 1);

  trace.registration(90010, 2500, 202);
  trace.registration(90020, 50, -1);
  assert(trace.data().registrations == 2);
  assert(trace.data().lastRegistrationDurationMs == 50);
  assert(trace.data().maxRegistrationDurationMs == 2500);
  trace.loop(100, 90000);
  trace.loop(2700, 80000);
  trace.loop(2702, 95000);
  assert(trace.data().maxLoopGapMs == 2600);
  assert(trace.data().minimumFreeHeap == 80000);

  // Frozen snapshots cannot change when the live ring wraps.
  auto frozen = trace.snapshot(180004, ApcDiagnostics::NoObservation);
  const uint32_t checksum = apcTraceChecksum(frozen);
  const uint32_t firstEvent = trace.data().totalEvents;
  for (uint32_t i = 0; i < 500; ++i)
    trace.record(ApcDiagnostics::RegisterStart, i, -1, i);
  assert(trace.data().count == ApcTraceSnapshot::kCapacity);
  const auto& data = trace.data();
  const uint32_t first = (data.head + ApcTraceSnapshot::kCapacity - data.count) % ApcTraceSnapshot::kCapacity;
  for (uint32_t i = 0; i < data.count; ++i)
    assert(data.events[(first + i) % ApcTraceSnapshot::kCapacity].number == firstEvent + 500 - data.count + 1 + i);
  assert(apcTraceChecksum(frozen) == checksum);
  assert(frozen.reason == ApcDiagnostics::NoObservation && frozen.capturedAtMs == 180004);
  frozen.reason = ApcDiagnostics::UnconfirmedWrite;
  assert(apcTraceChecksum(frozen) != checksum);

  // Pause/resume gives a fresh grace window without falsifying cumulative counts.
  trace.resumed(200000);
  assert(trace.data().acceptedObservations == 1);
  assert(!trace.data().observationMask);
  assert(!trace.stale(289999) && trace.stale(290000));
  trace.observe(290001, 1, 20, 0);
  assert(trace.data().acceptedObservations == 2 && !trace.stale(290002));

  trace.begin(43, 3, UINT32_MAX - 500, 1000);
  assert(!trace.stale(500));
  assert(trace.stale(90000));
  trace.loop(UINT32_MAX - 5, 900);
  trace.loop(4, 1000);
  assert(trace.data().maxLoopGapMs == 10);

  ApcPause pause;
  assert(!pause.active());
  assert(!pause.start(0, 0) && !pause.start(0, 901));
  assert(pause.start(UINT32_MAX - 500, 1));
  assert(pause.active() && pause.remaining(UINT32_MAX - 500) == 1000);
  assert(!pause.expired(498) && pause.remaining(498) == 1);
  assert(pause.expired(499) && pause.remaining(499) == 0);
  pause.stop();
  assert(!pause.active() && !pause.expired(1000));
  assert(pause.start(1000, 900));
  assert(!pause.expired(900999) && pause.expired(901000));
  puts("PASS: bounded history, immutable snapshots, checksum, useful-traffic detection, loop/heap metrics, pause/resume, timer wrap");
}
