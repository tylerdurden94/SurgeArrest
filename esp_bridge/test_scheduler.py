"""Exercise production APC scheduling against a host clock/network double."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

PROJECT = Path(__file__).resolve().parent


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--zig', type=Path)
    parser.add_argument('--cxx', default='g++')
    args = parser.parse_args()
    source = (PROJECT / 'src/apc_lan.cpp').read_text()
    definitions = []
    for name in ['clearSession', 'stopBatch', 'handleCommands', 'acceptObservation', 'registerLocal',
                 'sendRegistration', 'registrationWorker', 'startWorker', 'pollRegistration',
                 'invalidateRegistration', 'nextOperation', 'continuationStatus', 'acceptWriteAck', 'deferTraffic',
                 'readRejected', 'requestRead', 'refreshStates', 'tick', 'queue', 'resume']:
        definitions.append(re.search(r'^\w+ ApcLan::' + name + r'\(.*?^\}', source, re.M | re.S)[0])
    harness = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "Arduino.h"
#define private public
#include "apc_lan.h"
#undef private
uint32_t clockMs = 0;
uint32_t millis() { return clockMs; }
constexpr int WL_CONNECTED = 3;
int wifiStatus = WL_CONNECTED;
struct {
  int status() { return wifiStatus; }
  struct Address { String toString() const { return "192.0.2.10"; } };
  Address localIP() const { return {}; }
} WiFi;
struct { uint32_t getFreeHeap() { return 100000; } } ESP;
struct { void printf(const char*, ...) {} } Serial;
const char* kNames[] = {"outlet1", "outlet2", "outlet3", "usb_charger1", "usb_charger2", "led"};
int propertyIndex(const String& name) {
  for (int i = 0; i < 6; ++i) if (name == kNames[i]) return i;
  return -1;
}
bool lastFresh = false;
bool lastKeepAlive = false;
int registrations = 0;
int responseCode = 202;
bool taskAvailable = true;
constexpr int pdPASS = 1, pdTRUE = 1, portMAX_DELAY = -1;
struct TestQueue {
  size_t size;
  bool full;
  unsigned char data[64];
};
QueueHandle_t xQueueCreate(int depth, size_t size) {
  assert(depth == 1 && size <= 64);
  return new TestQueue{size, false, {}};
}
void vQueueDelete(QueueHandle_t q) { delete q; }
int xTaskCreate(void(*)(void*), const char*, int, void*, int, void*) {
  return taskAvailable;
}
int xQueueSend(QueueHandle_t q, const void* data, int wait) {
  assert(wait == 0 || wait == portMAX_DELAY);
  assert(!q->full);
  memcpy(q->data, data, q->size);
  q->full = true;
  return pdTRUE;
}
struct WaitingForJob {};
int xQueueReceive(QueueHandle_t q, void* data, int wait) {
  if (!q->full && wait == portMAX_DELAY) throw WaitingForJob{};
  if (!q->full) return 0;
  memcpy(data, q->data, q->size);
  q->full = false;
  return pdTRUE;
}
class WebServer {
 public:
  void send(int status, const char*, const String&) { assert(status == 200); }
};
bool ApcLan::fromStrip(WebServer&) const { return true; }
String jsonString(const String& value) { return String("\"") + value + "\""; }
String packet;
bool ApcLan::encryptAndSign(const String& plain, String&, String&) {
  packet = plain;
  return true;
}
void delay(unsigned ms) { clockMs += ms; }
struct IPAddress { bool fromString(const char*) { return true; } };
struct WiFiClient {
  char reply[96] = {};
  unsigned pos=0;
  int connectMs=0;
  bool connect(IPAddress, int port, int timeout) {
    assert(port == 80);
    connectMs=timeout;
    ++registrations;
    return responseCode != -1;
  }
  void setNoDelay(bool value) { assert(value); }
  size_t write(const uint8_t* data,size_t size) {
    const char* s=reinterpret_cast<const char*>(data);
    const bool fresh=!strncmp(s,"POST ",5);
    assert(connectMs==(fresh ? 5000 : 1500));
    assert(pos==0 && size==strlen(s));
    const char* split=strstr(s,"\r\n\r\n");
    assert(split && strstr(s,"\r\nConnection: close\r\n"));
    assert(strstr(s, fresh ? "POST /local_reg.json HTTP/1.1\r\n" : "PUT /local_reg.json HTTP/1.1\r\n")==s);
    assert(strstr(s,"\r\nContent-Type: application/json\r\n"));
    size_t length=0;
    const char* header=strstr(s,"Content-Length:");
    assert(header && sscanf(header,"Content-Length: %zu",&length)==1 && length==strlen(split+4));
    lastKeepAlive = !fresh && strstr(split+4, "\"notify\":0");
    const char* expected = fresh || lastKeepAlive
      ? "{\"local_reg\":{\"uri\":\"/local_lan\",\"notify\":0,\"ip\":\"192.0.2.10\",\"port\":8080}}"
      : "{\"local_reg\":{\"uri\":\"/local_lan\",\"notify\":1,\"ip\":\"192.0.2.10\",\"port\":8080}}";
    assert(!strcmp(split+4,expected));
    lastFresh = fresh;
    if(responseCode == -3) return size-1;
    if(responseCode == -7) strcpy(reply,"HTTP/1.1 2020 Bad\r\n\r\n");
    if(responseCode > 0) snprintf(reply,sizeof(reply),"HTTP/1.1 %d Response\r\nContent-Length: 0\r\n\r\n",responseCode);
    return size;
  }
  int available() { return reply[pos]!=0; }
  bool connected() { return responseCode!=-5; }
  int read() { return reply[pos++]; }
  void stop() {}
};
void ApcLan::captureIncident(ApcDiagnostics::Reason) { incidentAvailable_ = true; }
'''
    harness += '\n'.join(definitions)
    harness += r'''
// Run the actual worker until it blocks on an empty job queue. Scheduler
// steps can run independently of the worker to model network latency.
void complete(ApcLan& b, int status = 202) {
  assert(b.registering_ && b.mailbox_.jobs->full);
  responseCode = status;
  try { ApcLan::registrationWorker(&b.mailbox_); }
  catch (const WaitingForJob&) {}
  responseCode = 202;
  assert(b.mailbox_.results->full);
  b.pollRegistration();
}
void step(ApcLan& b) {
  b.tick();
  if (b.registering_) complete(b);
}
int main() {
  {
    ApcLan::Registration job{};
    strcpy(job.strip,"192.0.2.30");
    WiFi.localIP().toString().toCharArray(job.local,sizeof(job.local));
    const int cases[] = {202,503,-1,-3,-5,-7,-11};
    for (int result : cases) {
      responseCode=result;
      const auto started=clockMs;
      assert(ApcLan::sendRegistration(job)==result);
      if(result==-11) assert(clockMs-started==2300);
    }
    responseCode=202;
    registrations=0;
    puts("PASS: registration framing, connect failure, short write, early close, malformed HTTP, response timeout");
  }
  WebServer strip;
  WebServer server;
  // The very first fetch must carry the requested write, even if a
  // startup read is outstanding or the cache already matches the target.
  for (int target=0; target<=1; ++target) {
    ApcLan b;
    b.configured_ = b.haveNetworkState_ = b.lastNetworkConnected_ = b.sessionReady_ = true;
    b.freshRegistration_ = false;
    clockMs = 100000;
    b.requestRead(1,0);
    b.handleCommands(server);
    assert(b.reads_[1].id == 1);
    b.values_[0] = target;
    assert(b.queue("outlet1",target));
    b.refreshStates();
    assert(!b.reads_[0].active);
    b.clearSession();
    b.sessionReady_ = true;
    b.queue("outlet1",target);
    b.handleCommands(server);
    assert(strstr(packet.text,"\"properties\"") && strstr(packet.text,"outlet1"));
    assert(strstr(packet.text,target ? "\"value\":1" : "\"value\":0"));
    assert(b.values_[0]==-1 && b.deliveries_[0].attempts==1);
    b.queue("outlet1",target);
    b.handleCommands(server);
    assert(strstr(packet.text,"\"data\":{}"));
    b.acceptObservation(0,1,target);
    assert(b.deliveries_[0].waitingForAck(clockMs));
    assert(b.acceptWriteAck(clockMs,1,200)==206);
    b.handleCommands(server);
    assert(strstr(packet.text,"property.json?name=outlet1"));
    b.acceptObservation(0,b.reads_[0].id,target);
    assert(b.deliveries_[0].phase==ApcDelivery::Confirmed && b.deliveries_[0].attempts==1);
    // Even a new explicit request for the same state must get a write.
    b.queue("outlet1",target);
    b.handleCommands(server);
    assert(strstr(packet.text,"\"properties\"") && b.deliveries_[0].id==2);
  }
  puts("PASS: direct ON and OFF on first fetch, duplicate coalescing, ACK then readback");
  // A missing ACK must stop other commands and prevent any replay.
  // A failed TCP connect sent no registration. Retry the latest request.
  {
    ApcLan b;
    clockMs=100000;
    b.configured_=b.haveNetworkState_=b.lastNetworkConnected_=true;
    b.queue("outlet1",1);
    b.tick();
    clockMs+=5007;
    complete(b,-1);
    clockMs+=499;
    b.tick();
    assert(!b.registering_);
    b.queue("outlet1",0);
    ++clockMs;
    b.tick();
    assert(b.registering_ && b.registeringFresh_);
    complete(b,-1);
    clockMs+=1499;
    b.tick();
    assert(!b.registering_);
    b.queue("outlet1",1);
    ++clockMs;
    step(b);
    assert(registrations==3);
    b.sessionReady_=true;
    b.freshRegistration_=false;
    b.handleCommands(server);
    assert(strstr(packet.text,"\"value\":1") && b.deliveries_[0].id==3);
    registrations=0;
  }
  // Missing ACK, followed by a signed read. Only a separately requested
  // ON may proceed, and only after the strip explicitly reports OFF.
  for(int scenario=0;scenario<4;++scenario) {
    ApcLan b;
    b.configured_=b.sessionReady_=b.haveNetworkState_=b.lastNetworkConnected_=true;
    b.freshRegistration_=false;
    clockMs=200000;
    b.queue("outlet1",1);
    b.handleCommands(server);
    clockMs+=2499;
    b.tick();
    assert(!b.registering_);
    ++clockMs;
    step(b);
    assert(registrations==1 && !lastFresh);
    clockMs+=299;
    if(scenario!=2) b.queue("outlet1",1);
    b.handleCommands(server);
    assert(strstr(packet.text,"property.json?name=outlet1"));
    b.acceptObservation(0,99,0);
    assert(b.deliveries_[0].phase==ApcDelivery::Awaiting);
    if(scenario==3) b.acceptWriteAck(clockMs,1,200);
    b.acceptObservation(0,1,scenario==0);
    if(scenario==0) assert(b.deliveries_[0].phase==ApcDelivery::Confirmed);
    if(scenario==1) {
      assert(b.deliveries_[0].phase==ApcDelivery::Queued && b.deliveries_[0].id==2);
      b.handleCommands(server);
      assert(strstr(packet.text,"\"value\":1"));
      assert(b.acceptWriteAck(clockMs,1,200)==200 && !b.deliveries_[0].acknowledged);
      assert(b.acceptWriteAck(clockMs,2,200)==206);
      b.handleCommands(server);
      b.acceptObservation(0,2,1);
      assert(b.deliveries_[0].phase==ApcDelivery::Confirmed);
    } else {
      b.handleCommands(server);
      assert(!strstr(packet.text,"\"properties\""));
    }
    registrations=0;
  }
  puts("PASS: failed TCP connect, newest intent, dropped ACK, signed recovery and duplicate ON");
  ApcLan silent;
  silent.configured_ = silent.haveNetworkState_ = silent.lastNetworkConnected_ = true;
  silent.sessionReady_ = true;
  silent.freshRegistration_ = false;
  silent.queue("outlet1", 1);
  silent.queue("outlet3", 1);
  silent.handleCommands(strip);
  silent.handleCommands(strip);
  assert(silent.deliveries_[0].attempts == 1);
  clockMs += 10000;
  silent.handleCommands(strip);
  assert(strstr(packet.text, "\"data\":{}"));
  step(silent);
  assert(!silent.deliveries_[0].pending() && !silent.deliveries_[2].pending());
  assert(silent.values_[0] == -1 && !silent.reads_[0].active);
  assert(!silent.queue("outlet1", 1));
  for (int i=0; i<60; ++i) { clockMs+=1000; step(silent); }
  assert(!registrations && !silent.deliveries_[2].attempts);
  assert(silent.queue("outlet1", 1));
  ApcLan bridge;
  bridge.configured_ = true;
  bridge.diagnostics_.begin(1, 1, 0, 100000);
  clockMs = 100;
  step(bridge);
  assert(registrations == 1 && lastFresh && !bridge.notificationPending_);
  for (auto& read : bridge.reads_) assert(read.active && read.queued);
  clockMs += 4999;
  step(bridge);
  assert(registrations == 1 && !bridge.sessionReady_);
  bridge.sessionReady_ = true; // The strip initiated the key exchange.
  bridge.freshRegistration_ = false;
  bridge.lastCallbackMs_ = clockMs;
  clockMs += 499;
  step(bridge);
  assert(registrations == 1);
  clockMs++;
  step(bridge);
  assert(registrations == 2 && !lastFresh && bridge.notificationPending_);
  for (auto& read : bridge.reads_) { read.sent(1, clockMs); read.finish(); }
  bridge.sessionReady_ = bridge.sessionHasTraffic_ = true;
  bridge.freshRegistration_ = bridge.notificationPending_ = false;  // Startup handshake and fetch.
  bridge.lastCallbackMs_ = clockMs;
  const auto refreshAt = bridge.lastRefreshMs_;
  // The startup snapshot is over. No registration while the strip is idle.
  const int atIdle = registrations;
  const auto idleStart = clockMs;
  for (clockMs += 1000; clockMs - idleStart <= 600000; clockMs += 1000) {
    step(bridge);
    assert(bridge.lastRefreshMs_ == refreshAt && !bridge.incidentAvailable_);
  }
  assert(registrations == atIdle);
  bool write;
  assert(bridge.nextOperation(clockMs, write) == -1);
  // First fetch after a long idle. Late transport completion must not
  // invalidate a write that was already fetched during registration.
  ApcLan slow;
  slow.configured_ = slow.haveNetworkState_ = slow.lastNetworkConnected_ = true;
  clockMs += 36000000;
  slow.queue("outlet1",1);
  slow.tick();
  assert(slow.registering_ && slow.registeringFresh_);
  clockMs += 450;
  slow.sessionReady_=true;
  slow.freshRegistration_=false;
  slow.handleCommands(server);
  assert(strstr(packet.text,"\"properties\"") && slow.deliveries_[0].attempts==1);
  clockMs += 6828;
  complete(slow,-11);
  assert(slow.sessionReady_ && !slow.notificationPending_ && !slow.freshRegistration_);
  slow.queue("outlet1",1);
  clockMs+=3172;
  step(slow);
  assert(slow.deliveries_[0].phase==ApcDelivery::Unconfirmed && slow.values_[0]==-1);
  assert(!slow.queue("outlet1",1));
  clockMs+=30000;
  slow.tick();
  assert(slow.queue("outlet1",1));
  slow.queue("outlet1",0);
  slow.sessionReady_ = true;
  slow.handleCommands(server);
  assert(strstr(packet.text,"\"value\":0") && slow.deliveries_[0].attempts==1);
  assert(slow.acceptWriteAck(clockMs,3,200)==206);
  slow.handleCommands(server);
  slow.acceptObservation(0,slow.reads_[0].id,1);
  assert(slow.deliveries_[0].phase==ApcDelivery::Awaiting);
  clockMs+=2000;
  slow.handleCommands(server);
  assert(strstr(packet.text,"property.json?name="));
  slow.acceptObservation(0,slow.reads_[0].id,0);
  assert(slow.deliveries_[0].phase==ApcDelivery::Confirmed && slow.deliveries_[0].attempts==1);
  // A PUT that completes after a fetch must not arm a stale notification.
  ApcLan late;
  late.configured_ = late.haveNetworkState_ = late.lastNetworkConnected_ = true;
  late.sessionReady_ = true;
  late.lastCallbackMs_ = clockMs - 501;
  late.freshRegistration_ = false;
  late.queue("outlet1", 1);
  late.tick();
  late.handleCommands(server);
  assert(late.acceptWriteAck(clockMs,1,200)==206);
  late.handleCommands(server);
  late.acceptObservation(0, 1, 1);
  complete(late);
  assert(!late.notificationPending_ && late.values_[0] == 1);
  // A disconnect, diagnostic pause or reconfiguration must be able to
  // discard a queued result without starting a second worker.
  clockMs += 500;
  late.queue("outlet1", 0);
  late.tick();
  assert(late.registering_);
  wifiStatus = 0;
  late.tick();
  complete(late, 500);
  assert(!late.sessionReady_ && late.lastRegisterStatus_ == 202);
  clockMs += 45000;
  late.tick();
  assert(!late.deliveries_[0].pending());
  wifiStatus = WL_CONNECTED;
  late.tick();
  late.invalidateRegistration();
  late.pause_.start(clockMs, 10);
  complete(late);
  assert(!late.notificationPending_);
  // Failure to allocate a worker must never block or flood the loop.
  ApcLan exhausted;
  exhausted.configured_ = true;
  taskAvailable = false;
  exhausted.tick();
  assert(!exhausted.registering_ && exhausted.lastRegisterStatus_ == -101);
  taskAvailable = true;
  clockMs += 9999;
  exhausted.tick();
  assert(!exhausted.registering_);
  clockMs++;
  step(exhausted);
  assert(exhausted.lastRegisterStatus_ == 202);
  puts("PASS: delayed POST/PUT, early callbacks, missing ACK, cache invalidation, disconnect, pause, worker failure");
  bridge.sessionReady_ = true;
  bridge.freshRegistration_ = false;
  bridge.lastCallbackMs_ = clockMs - 501;
  // A routine queues three controls nearly simultaneously. Each write must
  // wait until the previous write's confirmation read succeeds or expires.
  bridge.nextRequestId_ = 9;
  bridge.queue("usb_charger2", 1);
  clockMs += 27; bridge.queue("outlet3", 1);
  clockMs += 28; bridge.queue("usb_charger1", 1);
  step(bridge);
  assert(!lastFresh && bridge.sessionReady_ && bridge.notificationPending_);
  bridge.notificationPending_ = false;
  assert(bridge.nextOperation(clockMs, write) == 4 && write);
  bridge.deliveries_[4].sent(clockMs);
  bridge.requestRead(4, 9);
  clockMs += 65;
  assert(bridge.nextOperation(clockMs, write) == -1);
  clockMs += 943;  // No notification while awaiting an ACK.
  const int beforeAck = registrations;
  step(bridge);
  assert(registrations == beforeAck);
  assert(bridge.nextOperation(clockMs, write) == -1);
  assert(bridge.acceptWriteAck(clockMs, 11, 200) == 200); // Queued, never sent.
  assert(bridge.acceptWriteAck(clockMs, 9, 503) == 200);
  assert(bridge.nextOperation(clockMs, write) == -1);
  assert(bridge.acceptWriteAck(clockMs, 9, 200) == 206);
  assert(bridge.acceptWriteAck(clockMs, 9, 200) == 200);
  clockMs += 299;
  step(bridge);
  assert(registrations == beforeAck);
  assert(bridge.nextOperation(clockMs, write) == 4 && !write);
  bridge.reads_[4].sent(18, clockMs);
  bridge.continuationPending_ = false; // Fetch received.
  const int beforeBusy = registrations;
  bridge.freshRegistration_ = false;
  bridge.lastCallbackMs_ = clockMs;
  clockMs += 221; step(bridge);
  assert(registrations == beforeBusy);
  bridge.readRejected(18, 503);
  clockMs += 1999; step(bridge);
  assert(registrations == beforeBusy && !bridge.freshRegistration_);
  clockMs++; step(bridge);
  assert(bridge.nextOperation(clockMs, write) == 4 && !write);
  assert(!bridge.reads_[4].matches(18, clockMs) && bridge.reads_[4].attempts == 1);
  bridge.reads_[4].sent(19, clockMs);
  assert(bridge.deliveries_[4].confirm(9, 1));
  bridge.reads_[4].finish();
  assert(bridge.nextOperation(clockMs, write) == 2 && write);
  bridge.deliveries_[2].sent(clockMs);
  bridge.requestRead(2, 10);
  const int beforeTimeout = registrations;
  clockMs += 2499; step(bridge);
  assert(registrations == beforeTimeout);
  assert(bridge.nextOperation(clockMs, write) == -1);
  assert(bridge.acceptWriteAck(clockMs, 10, 200) == 206);
  clockMs++;
  assert(bridge.nextOperation(clockMs, write) == 2 && !write);
  for (unsigned attempt = 1; attempt <= 3; ++attempt) {
    bridge.reads_[2].sent(20 + attempt, clockMs);
    bridge.readRejected(20 + attempt, 503);
    clockMs += 2000 * attempt;
    step(bridge);
  }
  step(bridge);
  assert(bridge.deliveries_[2].phase == ApcDelivery::Unconfirmed);
  assert(bridge.deliveries_[2].attempts == 1);
  assert(bridge.nextOperation(clockMs, write) == -1);
  // Exhausted readback on a busy strip stops this routine. A new
  // explicit command after cooldown goes straight to the strip.
  assert(!bridge.deliveries_[3].pending() && !bridge.deliveries_[3].attempts);
  clockMs += 30000;
  step(bridge);
  assert(bridge.queue("usb_charger1", 1));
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
  step(bridge);
  assert(!bridge.deliveries_[1].pending() && !bridge.deliveries_[3].pending());
  // Expired commands cannot interfere with a separate refresh.
  clockMs += 30000;
  step(bridge);
  // A missing read callback can re-key to retry the read, with no write replay.
  bridge.requestRead(5, 0); bridge.reads_[5].sent(30, clockMs);
  bridge.freshRegistration_ = false;
  clockMs += 6000; step(bridge);
  assert(bridge.freshRegistration_ && bridge.nextOperation(clockMs, write) == 5 && !write);
  clockMs += 45000; step(bridge);
  assert(bridge.nextOperation(clockMs, write) == -1);
  // A completed exchange gets one PUT notify=0. Never renew an idle
  // session forever. Expiry must work through the millis() rollover.
  ApcLan idle;
  idle.configured_ = idle.haveNetworkState_ = idle.lastNetworkConnected_ = true;
  idle.sessionReady_ = idle.sessionHasTraffic_ = true;
  idle.freshRegistration_ = false;
  clockMs = 0xfffff000u;
  idle.lastCallbackMs_ = idle.lastRegisterMs_ = clockMs;
  idle.requestRead(0, 0);
  idle.handleCommands(server);
  idle.acceptObservation(0, 1, 1);
  const int beforeKeep = registrations;
  clockMs += 9999;
  step(idle);
  assert(registrations == beforeKeep);
  clockMs++;
  step(idle);
  assert(registrations == beforeKeep + 1 && lastKeepAlive && !idle.notificationPending_);
  clockMs += 19999;
  step(idle);
  assert(registrations == beforeKeep + 1 && idle.sessionReady_);
  clockMs++;
  step(idle);
  assert(registrations == beforeKeep + 1 && !idle.sessionReady_);
  clockMs += 300000;
  idle.queue(String("outlet2"), 1);
  const int beforeIdleCommand = registrations;
  step(idle);
  assert(registrations == beforeIdleCommand + 1 && lastFresh && !idle.sessionReady_);
  idle.sessionReady_ = true;  // Registration received a handshake without a fetch.
  idle.freshRegistration_ = false;
  idle.lastCallbackMs_ = clockMs;
  clockMs += 500;
  step(idle);
  assert(registrations == beforeIdleCommand + 2 && !lastFresh && !lastKeepAlive && idle.notificationPending_);
  clockMs += 10000;
  step(idle);
  assert(registrations == beforeIdleCommand + 2);
  // A strip that accepts registration but never starts key exchange gets
  // bounded POSTs only. Late key exchange cannot send a command after expiry.
  ApcLan noKey;
  noKey.configured_ = noKey.haveNetworkState_ = noKey.lastNetworkConnected_ = true;
  noKey.queue(String("outlet2"), 1);
  const uint32_t noKeyAt = clockMs;
  int noKeyPosts = 0;
  for (; clockMs <= noKeyAt + 46000; clockMs += 100) {
    const int prior = registrations;
    step(noKey);
    if (registrations == prior) continue;
    assert(lastFresh && !noKey.notificationPending_);
    ++noKeyPosts;
  }
  assert(noKeyPosts == 2 && noKey.deliveries_[1].phase == ApcDelivery::Unconfirmed);
  noKey.sessionReady_ = true;
  noKey.freshRegistration_ = false;
  const int afterExpiry = registrations;
  step(noKey);
  assert(registrations == afterExpiry && noKey.deliveries_[1].attempts == 0);
  // A strip that only handshakes gets at most two fresh registrations over
  // the command lifetime, and never receives a stale write later.
  ApcLan stalled;
  stalled.configured_ = stalled.haveNetworkState_ = stalled.lastNetworkConnected_ = true;
  stalled.diagnostics_.begin(2, 1, clockMs, 100000);
  stalled.queue(String("outlet2"), 1);
  const uint32_t stalledAt = clockMs;
  int freshCount = 0;
  int notifyCount = 0;
  for (; clockMs <= stalledAt + 46000; clockMs += 100) {
    const int prior = registrations;
    step(stalled);
    if (registrations == prior) continue;
    if (!lastFresh) { ++notifyCount; continue; }
    ++freshCount;
    stalled.sessionReady_ = true;
    stalled.freshRegistration_ = false;
    stalled.lastCallbackMs_ = clockMs;
  }
  assert(freshCount == 2 && notifyCount == 2);
  assert(stalled.deliveries_[1].phase == ApcDelivery::Unconfirmed &&
         stalled.deliveries_[1].attempts == 0);
  // Healthy three-load routine ON followed by OFF while the maintenance PUT is still
  // completing. Exercise the payload builder through all six writes.
  ApcLan routine;
  routine.configured_ = routine.haveNetworkState_ = routine.lastNetworkConnected_ = true;
  routine.sessionReady_ = true;
  routine.freshRegistration_ = false;
  routine.lastCallbackMs_ = clockMs - 1000;
  for (int target = 1; target >= 0; --target) {
    for (int i = 2; i <= 4; ++i) assert(routine.queue(kNames[i], target));
    if (!target) {
      assert(routine.registering_ && routine.registeringKeepAlive_);
      complete(routine);
      assert(lastKeepAlive && !routine.notificationPending_);
      clockMs += 500;
    }
    for (int i = 2; i <= 4; ++i) {
      for (int phase = 1; phase < 3; ++phase) {
        const int count = registrations;
        step(routine);
        assert(registrations == count + 1 && !lastFresh && !lastKeepAlive);
        clockMs += 200;
        routine.handleCommands(strip);
        assert(strstr(packet.text, kNames[i]));
        clockMs += phase == 1 ? 680 : 40;
        routine.lastCallbackMs_ = clockMs;
        if (phase == 1) {
          assert(strstr(packet.text, "\"properties\""));
          assert(routine.acceptWriteAck(clockMs, routine.deliveries_[i].id, 200) == 206);
        } else {
          assert(strstr(packet.text, "property.json?name="));
          routine.acceptObservation(i, routine.reads_[i].id, target);
          assert(routine.continuationStatus(clockMs) == (phase == 2 && i == 4 ? 200 : 206));
        }
        clockMs += 3000;
      }
      assert(routine.deliveries_[i].attempts == 1 && routine.values_[i] == target);
      assert(routine.deliveries_[i].phase == ApcDelivery::Confirmed);
    }
    clockMs += 7000;
    routine.tick();
    assert(routine.registeringKeepAlive_ && routine.registering_);
  }
  complete(routine, -11);
  assert(!routine.freshRegistration_ && !routine.notificationPending_);
  ApcLan overlap;
  overlap.configured_ = overlap.haveNetworkState_ = overlap.lastNetworkConnected_ = true;
  overlap.freshRegistration_ = false;
  overlap.sessionReady_ = overlap.keepAliveDue_ = true;
  overlap.lastFreshRegisterMs_ = overlap.lastCallbackMs_ = overlap.lastRegisterMs_ = clockMs - 10000;
  overlap.tick();
  assert(overlap.registeringKeepAlive_);
  clockMs += 32;
  assert(overlap.queue("outlet1", 1));
  complete(overlap, -11);
  assert(!overlap.freshRegistration_);
  const int priorCount = registrations;
  clockMs += 500;
  step(overlap);
  assert(registrations == priorCount + 1 && !lastKeepAlive && !lastFresh);
  overlap.handleCommands(server);
  assert(overlap.acceptWriteAck(clockMs,1,200)==206);
  overlap.handleCommands(server);
  overlap.acceptObservation(0,1,1);
  assert(overlap.deliveries_[0].phase==ApcDelivery::Confirmed && overlap.deliveries_[0].attempts==1);
  puts("PASS: maintenance timeout cannot delay a concurrent command until re-registration");
  const int beforeQuiet = registrations;
  clockMs += 60000;
  step(routine);
  assert(registrations == beforeQuiet && !routine.sessionReady_);
  puts("PASS: three-load routine ON/OFF, one write per load, overlapping maintenance, failed maintenance without retry");
  // A genuine Wi-Fi reconnect gets exactly one new full snapshot.
  bridge.haveNetworkState_ = true; bridge.lastNetworkConnected_ = false;
  clockMs += 1000; step(bridge);
  for (const auto& read : bridge.reads_) assert(read.active && read.queued);
  puts("PASS: direct delivery, missing ACK, batch stop, cooldown, idle expiry, one quiet PUT, rollover, fresh POST, duplicates, no replay, reconnect");
  return 0;
}
'''
    with tempfile.TemporaryDirectory(prefix='apc-demand-test-') as directory:
        tmp = Path(directory)
        (tmp / 'Arduino.h').write_text(r'''
#pragma once
#include <stdint.h>
struct TestQueue;
using QueueHandle_t = TestQueue*;
struct String {
  char text[256] = {};
  unsigned length = 0;
  String() = default;
  String(const char* value) { append(value); }
  void toCharArray(char* out, unsigned capacity) const {
    for (unsigned i = 0; i < capacity; ++i) {
      out[i] = text[i];
      if (!text[i]) return;
    }
  }
  String(int value) : String(static_cast<uint32_t>(value)) {}
  String(uint32_t value) {
    char digits[10];
    unsigned count = 0;
    do { digits[count++] = '0' + value % 10; value /= 10; } while (value);
    while (count) text[length++] = digits[--count];
  }
  void append(const char* value) {
    while (*value && length + 1 < sizeof(text)) text[length++] = *value++;
    text[length] = 0;
  }
  bool operator==(const String& other) const {
    if (length != other.length) return false;
    for (unsigned i = 0; i < length; ++i) if (text[i] != other.text[i]) return false;
    return true;
  }
  friend String operator+(String left, const String& right) {
    left.append(right.text);
    return left;
  }
  String& operator+=(const String& right) { append(right.text); return *this; }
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
