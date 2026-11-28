"""Exercise production APC scheduling against a host clock/network double."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

PROJECT = Path(__file__).resolve().parent


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--zig', required=True, type=Path)
    parser.add_argument('--cxx', default='g++')
    args = parser.parse_args()
    source = (PROJECT / 'src/apc_lan.cpp').read_text()
    definitions = []
    for name in ['nextOperation', 'continuationStatus', 'acceptWriteAck', 'deferTraffic',
                 'readRejected', 'requestRead', 'refreshStates', 'tick', 'queue', 'resume']:
        definitions.append(re.search(r'^\w+ ApcLan::' + name + r'\(.*?^\}', source, re.M | re.S)[0])
    harness = r'''
#include <assert.h>
#include <stdio.h>
#include "Arduino.h"
#define private public
#include "apc_lan.h"
#undef private
uint32_t clockMs = 0;
uint32_t millis() { return clockMs; }
constexpr int WL_CONNECTED = 3;
struct { int status() { return WL_CONNECTED; } } WiFi;
struct { uint32_t getFreeHeap() { return 100000; } } ESP;
struct { void printf(const char*, ...) {} } Serial;
const char* kNames[] = {"outlet1", "outlet2", "outlet3", "usb_charger1", "usb_charger2", "led"};
int propertyIndex(const String&) { return 1; }
bool lastFresh = false;
int registrations = 0;
bool ApcLan::registerLocal(bool fresh) {
  ++registrations; lastFresh = fresh;
  lastRegisterMs_ = millis(); lastRegisterStatus_ = 202;
  if (fresh) { lastFreshRegisterMs_ = millis(); clearSession(); }
  return true;
}
void ApcLan::clearSession() { sessionReady_ = sessionHasTraffic_ = continuationPending_ = false; }
void ApcLan::captureIncident(ApcDiagnostics::Reason) { incidentAvailable_ = true; }
'''
    harness += '\n'.join(definitions)
    harness += r'''
int main() {
  ApcLan bridge;
  bridge.configured_ = true;
  bridge.diagnostics_.begin(1, 1, 0, 100000);
  clockMs = 100;
  bridge.tick();
  for (auto& read : bridge.reads_) assert(read.active && read.queued);
  for (auto& read : bridge.reads_) { read.sent(1, clockMs); read.finish(); }
  bridge.sessionReady_ = true;
  const auto refreshAt = bridge.lastRefreshMs_;
  // The startup snapshot is over. No registration while the strip is idle.
  const int atIdle = registrations;
  for (clockMs = 1100; clockMs <= 601100; clockMs += 1000) {
    bridge.tick();
    assert(bridge.lastRefreshMs_ == refreshAt && !bridge.incidentAvailable_);
  }
  assert(registrations == atIdle);
  bool write;
  assert(bridge.nextOperation(clockMs, write) == -1);
  bridge.sessionReady_ = true;
  bridge.freshRegistration_ = false;
  // A routine queues three controls nearly simultaneously. Each write must
  // wait until the previous write's confirmation read succeeds or expires.
  bridge.deliveries_[4].queue(9, 1, clockMs);
  clockMs += 27; bridge.deliveries_[2].queue(10, 1, clockMs);
  clockMs += 28; bridge.deliveries_[3].queue(11, 1, clockMs);
  bridge.tick();
  assert(lastFresh && !bridge.sessionReady_);
  bridge.sessionReady_ = bridge.sessionHasTraffic_ = true;
  assert(bridge.nextOperation(clockMs, write) == 4 && write);
  bridge.deliveries_[4].sent(clockMs);
  bridge.requestRead(4, 9);
  clockMs += 65;
  assert(bridge.nextOperation(clockMs, write) == -1);
  clockMs += 943;  // v35 re-registered here in the failed monitor trace.
  const int beforeAck = registrations;
  bridge.tick();
  assert(registrations == beforeAck);
  assert(bridge.nextOperation(clockMs, write) == -1);
  assert(bridge.acceptWriteAck(clockMs, 11, 200) == 200); // Queued, never sent.
  assert(bridge.acceptWriteAck(clockMs, 9, 503) == 200);
  assert(bridge.nextOperation(clockMs, write) == -1);
  assert(bridge.acceptWriteAck(clockMs, 9, 200) == 206);
  assert(bridge.acceptWriteAck(clockMs, 9, 200) == 200);
  clockMs += 2999;
  bridge.tick();
  assert(registrations == beforeAck);
  assert(bridge.nextOperation(clockMs, write) == 4 && !write);
  bridge.reads_[4].sent(18, clockMs);
  bridge.continuationPending_ = false; // Fetch received.
  const int beforeBusy = registrations;
  bridge.freshRegistration_ = false;
  bridge.lastCallbackMs_ = clockMs;
  clockMs += 221; bridge.tick();
  assert(registrations == beforeBusy);
  bridge.readRejected(18, 503);
  clockMs += 1999; bridge.tick();
  assert(registrations == beforeBusy && !bridge.freshRegistration_);
  clockMs++; bridge.tick();
  assert(bridge.nextOperation(clockMs, write) == 4 && !write);
  assert(!bridge.reads_[4].matches(18, clockMs) && bridge.reads_[4].attempts == 1);
  bridge.reads_[4].sent(19, clockMs);
  assert(bridge.deliveries_[4].confirm(9, 1));
  bridge.reads_[4].finish();
  assert(bridge.nextOperation(clockMs, write) == 2 && write);
  bridge.deliveries_[2].sent(clockMs);
  bridge.requestRead(2, 10);
  const int beforeTimeout = registrations;
  clockMs += 9999; bridge.tick();
  assert(registrations == beforeTimeout);
  assert(bridge.nextOperation(clockMs, write) == -1);
  clockMs++;
  assert(bridge.nextOperation(clockMs, write) == 2 && !write);
  for (unsigned attempt = 1; attempt <= 3; ++attempt) {
    bridge.reads_[2].sent(20 + attempt, clockMs);
    bridge.readRejected(20 + attempt, 503);
    clockMs += 2000 * attempt;
    bridge.tick();
  }
  bridge.tick();
  assert(bridge.deliveries_[2].phase == ApcDelivery::Unconfirmed);
  assert(bridge.deliveries_[2].attempts == 1);
  assert(bridge.nextOperation(clockMs, write) == 3 && write);
  // A duplicate target cannot extend a live deadline or cause another write.
  bridge.queue(String("outlet2"), 1);
  auto id = bridge.deliveries_[1].id;
  auto start = bridge.deliveries_[1].queuedAt;
  clockMs += 50; bridge.queue(String("outlet2"), 1);
  assert(bridge.deliveries_[1].id == id && bridge.deliveries_[1].queuedAt == start);
  bridge.queue(String("outlet2"), 0);
  assert(bridge.deliveries_[1].id != id && bridge.deliveries_[1].target == 0);
  clockMs += 45000;
  assert(bridge.nextOperation(clockMs, write) == -1);
  bridge.tick();
  assert(!bridge.deliveries_[1].pending() && !bridge.deliveries_[3].pending());
  // A missing read callback can re-key to retry the read, with no write replay.
  bridge.requestRead(5, 0); bridge.reads_[5].sent(30, clockMs);
  bridge.freshRegistration_ = false;
  clockMs += 6000; bridge.tick();
  assert(bridge.freshRegistration_ && bridge.nextOperation(clockMs, write) == 5 && !write);
  clockMs += 45000; bridge.tick();
  assert(bridge.nextOperation(clockMs, write) == -1);
  // A strip that only handshakes gets at most two fresh registrations over
  // the command lifetime, and never receives a stale write later.
  ApcLan stalled;
  stalled.configured_ = stalled.haveNetworkState_ = stalled.lastNetworkConnected_ = true;
  stalled.diagnostics_.begin(2, 1, clockMs, 100000);
  stalled.queue(String("outlet2"), 1);
  const uint32_t stalledAt = clockMs;
  int freshCount = 0;
  for (; clockMs <= stalledAt + 46000; clockMs += 100) {
    const int prior = registrations;
    stalled.tick();
    if (registrations == prior || !lastFresh) continue;
    ++freshCount;
    stalled.sessionReady_ = true;
    stalled.freshRegistration_ = false;
    stalled.lastCallbackMs_ = clockMs;
  }
  assert(freshCount == 2);
  assert(stalled.deliveries_[1].phase == ApcDelivery::Unconfirmed &&
         stalled.deliveries_[1].attempts == 0);
  // A genuine Wi-Fi reconnect gets exactly one new full snapshot.
  bridge.haveNetworkState_ = true; bridge.lastNetworkConnected_ = false;
  clockMs += 1000; bridge.tick();
  for (const auto& read : bridge.reads_) assert(read.active && read.queued);
  puts("PASS: production scheduler startup, idle silence, serialized routine, busy read backoff, no write replay, expiry, reconnect snapshot");
}
'''
    with tempfile.TemporaryDirectory(prefix='apc-demand-test-') as directory:
        tmp = Path(directory)
        (tmp / 'Arduino.h').write_text(r'''
#pragma once
#include <stdint.h>
struct String {
  String() = default;
  String(const char*) {}
  String(uint32_t) {}
  friend String operator+(const char*, const String&) { return {}; }
  String operator+(const String&) const { return {}; }
};
uint32_t millis();
''')
        (tmp / 'WebServer.h').write_text('#pragma once\nclass WebServer;\n')
        (tmp / 'test.cpp').write_text(harness)
        binary = tmp / 'test.exe'
        compiler = [str(args.zig), 'c++'] if args.zig else [args.cxx]
        subprocess.run(compiler + ['-std=c++17', '-Wall', '-Wextra', '-Werror',
                        '-I' + str(tmp), '-I' + str(PROJECT / 'include'),
                        str(tmp / 'test.cpp'), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    main()
