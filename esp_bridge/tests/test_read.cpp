#include "apc_read.h"
#include "apc_delivery.h"
#include <assert.h>
#include <stdio.h>

int main() {
  ApcRead read;
  // Idle handshakes never manufacture a read, even over a long idle period.
  for (uint32_t now = 0; now < 3600000; now += 1000) {
    read.sessionChanged();
    assert(read.tick(now) == ApcRead::Waiting);
    assert(!read.active && !read.queued);
  }
  // A strip that never fetches a read has an absolute deadline. Re-keys do
  // not extend it, even if handshake activity continues throughout.
  read.request(100, 7);
  for (uint32_t now = 100; now < 45100; now += 1000) {
    read.sessionChanged();
    assert(read.tick(now) == ApcRead::Waiting);
  }
  assert(read.tick(45100) == ApcRead::Expired);
  assert(!read.active && !read.queued);
  read.sessionChanged();
  assert(!read.queued);

  // Lost callbacks get at most three attempts with new correlation IDs.
  read.request(50000, 9);
  for (uint32_t attempt = 1; attempt <= 3; ++attempt) {
    const uint32_t now = 50000 + (attempt - 1) * 6000;
    read.sent(attempt, now);
    assert(read.attempts == attempt && read.matches(attempt, now));
    assert(read.tick(now + 5999) == ApcRead::Waiting);
    assert(read.tick(now + 6000) == (attempt == 3 ? ApcRead::Expired : ApcRead::Retry));
    assert(!read.matches(attempt, now + 6000));
    read.sessionChanged();
  }
  assert(!read.active && !read.queued);

  // A session change rejects an old response without losing the scope,
  // deadline or attempt budget of the one requested property.
  read.request(100000, 10);
  read.sent(40, 100100);
  read.sessionChanged();
  assert(!read.matches(40, 100200));
  assert(read.generation == 10 && read.startedAt == 100000 && read.attempts == 1);
  read.sent(41, 100300);
  assert(read.matches(41, 100400));
  read.finish();
  read.sessionChanged();
  assert(!read.active && !read.queued && !read.matches(41, 100500));

  // A command read touches only its own outlet. Startup snapshots can finish
  // independently and stay finished through future keepalive handshakes.
  ApcRead outlets[6];
  outlets[2].request(200000, 22);
  for (int i = 0; i < 6; ++i) assert(outlets[i].active == (i == 2));
  for (int i = 0; i < 6; ++i) {
    outlets[i].request(300000);
    outlets[i].sent(100 + i, 300100);
    outlets[i].finish();
    outlets[i].sessionChanged();
    assert(!outlets[i].active && !outlets[i].queued);
  }

  // Clock wrap does not extend observation lifetime or permit late replies.
  read.request(0xfffffff0U);
  read.sent(99, 0xfffffff1U);
  assert(read.matches(99, 0x10));
  assert(!read.matches(99, uint32_t(0xfffffff0U + ApcRead::kLifetimeMs)));
  assert(read.tick(uint32_t(0xfffffff0U + ApcRead::kLifetimeMs)) == ApcRead::Expired);
  puts("PASS: idle quiescence, absolute expiry, bounded retries, re-key correlation, targeted reads, clock wrap");
}
