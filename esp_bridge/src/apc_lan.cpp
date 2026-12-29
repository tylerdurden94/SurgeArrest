#include "apc_lan.h"

#include <Preferences.h>
#include <WiFi.h>
#include <cJSON.h>
#include <esp_timer.h>
#include <esp_attr.h>
#include <esp_system.h>
#include <mbedtls/aes.h>
#include <mbedtls/base64.h>
#include <mbedtls/md.h>

namespace {
constexpr uint32_t kTraceMagic = 0x41504332;
// Separate RTC memory: no NVS/settings changes or flash writes. A captured first
// incident survives supported warm resets, not a power interruption/brownout.
struct RetainedTrace {
  uint32_t magic;
  uint32_t checksum;
  ApcTraceSnapshot trace;
};
RTC_NOINIT_ATTR RetainedTrace retainedTrace;

const char* traceKind(uint8_t kind) {
  static const char* const names[] = {"unknown", "boot", "register_start", "register_end",
    "key_exchange", "command_fetch", "write_sent", "read_sent", "observation",
    "callback_error", "read_rejected", "refresh", "retry_session", "watchdog_session",
    "queued", "unconfirmed", "pause", "resume", "cancelled", "loop_delay", "stall",
    "authenticated", "ignored", "callback_rejected", "network_state", "write_ack",
    "duplicate", "checked", "already_set", "mismatch"};
  static_assert(sizeof(names) / sizeof(names[0]) == ApcDiagnostics::Mismatch + 1,
                "Every diagnostic event needs a name");
  return kind < sizeof(names) / sizeof(names[0]) ? names[kind] : "unknown";
}
constexpr char kNames[][16] = {
    "outlet1", "outlet2", "outlet3", "usb_charger1", "usb_charger2", "led"};

int propertyIndex(const String& name) {
  for (int i = 0; i < 6; ++i) if (name == kNames[i]) return i;
  return -1;
}

bool hmacSha256(const uint8_t* key, size_t keyLength, const uint8_t* data,
                size_t dataLength, uint8_t output[32]) {
  const auto* md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  return md && mbedtls_md_hmac(md, key, keyLength, data, dataLength, output) == 0;
}

String b64(const uint8_t* data, size_t length) {
  unsigned char output[1024] = {};
  size_t used = 0;
  if (mbedtls_base64_encode(output, sizeof(output) - 1, &used, data, length) != 0)
    return String();
  output[used] = 0;
  return String(reinterpret_cast<const char*>(output));
}

String decimal(uint64_t value) {
  char buffer[24];
  snprintf(buffer, sizeof(buffer), "%llu", static_cast<unsigned long long>(value));
  return String(buffer);
}

String jsonString(const String& value) {
  String result = "\"";
  for (char c : value) {
    if (c == '\"' || c == '\\') result += '\\';
    if (static_cast<uint8_t>(c) >= 0x20) result += c;
  }
  return result + '\"';
}
}  // namespace

void ApcLan::begin() {
  const uint32_t resetReason = esp_reset_reason();
  freeHeapSample_ = ESP.getFreeHeap();
  lastHeapSampleMs_ = millis();
  diagnostics_.begin(esp_random(), resetReason, millis(), freeHeapSample_);
  incidentAvailable_ = resetReason != ESP_RST_POWERON && resetReason != ESP_RST_BROWNOUT &&
    retainedTrace.magic == kTraceMagic &&
    retainedTrace.trace.count <= ApcTraceSnapshot::kCapacity &&
    retainedTrace.trace.head < ApcTraceSnapshot::kCapacity &&
    retainedTrace.checksum == apcTraceChecksum(retainedTrace.trace);
  if (!incidentAvailable_) retainedTrace.magic = 0;
  Preferences prefs;
  if (!prefs.begin("apcbridge", true)) return;
  stripIp_ = prefs.getString("stripip", "");
  lanKey_ = prefs.getString("lankey", "");
  apiToken_ = prefs.getString("apitoken", "");
  keyId_ = prefs.getUInt("keyid", 0);
  prefs.end();
  IPAddress parsed;
  configured_ = parsed.fromString(stripIp_) && lanKey_.length() == 32 &&
    apiToken_.length() >= 24 && keyId_ != 0;
  clearSession();
}

bool ApcLan::provision(const String& ip, uint32_t keyId, const String& lanKey,
                       const String& apiToken) {
  IPAddress parsed;
  if (!parsed.fromString(ip) || keyId == 0 || lanKey.length() != 32 ||
      apiToken.length() < 24 || apiToken.length() > 64) return false;
  for (size_t i = 0; i < lanKey.length(); ++i)
    if (static_cast<uint8_t>(lanKey[i]) >= 128) return false;
  for (size_t i = 0; i < apiToken.length(); ++i)
    if (!isalnum(static_cast<unsigned char>(apiToken[i])) &&
        apiToken[i] != '-' && apiToken[i] != '_') return false;
  Preferences prefs;
  if (!prefs.begin("apcbridge", false)) return false;
  const bool okay = prefs.putString("stripip", ip) == ip.length() &&
    prefs.putString("lankey", lanKey) == lanKey.length() &&
    prefs.putString("apitoken", apiToken) == apiToken.length() &&
    prefs.putUInt("keyid", keyId) == sizeof(keyId);
  prefs.end();
  if (!okay) return false;
  stripIp_ = ip;
  lanKey_ = lanKey;
  apiToken_ = apiToken;
  keyId_ = keyId;
  configured_ = true;
  invalidateRegistration();
  clearSession();
  notificationPending_ = false;
  freshRegistration_ = true;
  lastRegisterMs_ = 0;
  lastFreshRegisterMs_ = 0;
  return true;
}

bool ApcLan::authorized(WebServer& server) const {
  if (!configured_ || server.header("X-APC-Token") != apiToken_) {
    server.send(401, "application/json", "{\"error\":\"unauthorized\"}");
    return false;
  }
  return true;
}

void ApcLan::clearSession() {
  notifyFailures_ = 0;
  keepAliveDue_ = false;
  // A handshake between the state read and the fetch invalidates that proof.
  // Preserve the original write deadline and never requeue a sent write.
  for (int i = 0; i < 6; ++i) {
    auto& command = deliveries_[i];
    if (command.phase == ApcDelivery::Queued && command.checked) {
      command.checked = false;
      requestRead(i, command.id);
    }
  }
  sessionReady_ = false;
  sessionHasTraffic_ = false;
  continuationPending_ = false;
  sequence_ = 1;
  memset(appSignKey_, 0, sizeof(appSignKey_));
  memset(appCryptoKey_, 0, sizeof(appCryptoKey_));
  memset(appIv_, 0, sizeof(appIv_));
  memset(devSignKey_, 0, sizeof(devSignKey_));
  memset(devCryptoKey_, 0, sizeof(devCryptoKey_));
  memset(devIv_, 0, sizeof(devIv_));
}

bool ApcLan::fromStrip(WebServer& server) const {
  IPAddress expected;
  return configured_ && expected.fromString(stripIp_) &&
         server.client().remoteIP() == expected;
}

void ApcLan::derive(uint8_t suffix, bool appDirection, uint8_t output[32]) const {
  const String material = appDirection
    ? random1_ + random2_ + time1_ + time2_ + char('0' + suffix)
    : random2_ + random1_ + time2_ + time1_ + char('0' + suffix);
  uint8_t first[32] = {};
  hmacSha256(reinterpret_cast<const uint8_t*>(lanKey_.c_str()), lanKey_.length(),
             reinterpret_cast<const uint8_t*>(material.c_str()), material.length(), first);
  uint8_t secondInput[128] = {};
  if (sizeof(first) + material.length() > sizeof(secondInput)) return;
  memcpy(secondInput, first, sizeof(first));
  memcpy(secondInput + sizeof(first), material.c_str(), material.length());
  hmacSha256(reinterpret_cast<const uint8_t*>(lanKey_.c_str()), lanKey_.length(),
             secondInput, sizeof(first) + material.length(), output);
}

void ApcLan::handleKeyExchange(WebServer& server) {
  if (pause_.active()) {
    if (fromStrip(server)) diagnostics_.record(ApcDiagnostics::CallbackRejected, millis(), -1, 0, 503);
    server.send(503, "application/json", "{}");
    return;
  }
  if (!fromStrip(server) || server.arg("plain").length() > 512) {
    server.send(403, "application/json", "{}");
    return;
  }
  cJSON* root = cJSON_Parse(server.arg("plain").c_str());
  cJSON* exchange = root ? cJSON_GetObjectItemCaseSensitive(root, "key_exchange") : nullptr;
  cJSON* keyId = exchange ? cJSON_GetObjectItemCaseSensitive(exchange, "key_id") : nullptr;
  cJSON* rnd = exchange ? cJSON_GetObjectItemCaseSensitive(exchange, "random_1") : nullptr;
  cJSON* timestamp = exchange ? cJSON_GetObjectItemCaseSensitive(exchange, "time_1") : nullptr;
  if (!cJSON_IsNumber(keyId) || keyId->valuedouble != keyId_ ||
      !cJSON_IsString(rnd) || !cJSON_IsNumber(timestamp) ||
      strlen(rnd->valuestring) != 16 || timestamp->valuedouble < 0) {
    cJSON_Delete(root);
    diagnostics_.record(ApcDiagnostics::CallbackError, millis(), -1, 0, 400);
    server.send(400, "application/json", "{}");
    return;
  }
  clearSession();
  random1_ = rnd->valuestring;
  time1_ = decimal(static_cast<uint64_t>(timestamp->valuedouble));
  random2_ = "";
  static const char alphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
  for (int i = 0; i < 16; ++i) random2_ += alphabet[esp_random() % 62];
  time2_ = decimal(static_cast<uint64_t>(esp_timer_get_time()));
  cJSON_Delete(root);
  uint8_t ivSeed[32] = {};
  derive(0, true, appSignKey_);
  derive(1, true, appCryptoKey_);
  derive(2, true, ivSeed);
  memcpy(appIv_, ivSeed, sizeof(appIv_));
  derive(0, false, devSignKey_);
  derive(1, false, devCryptoKey_);
  derive(2, false, ivSeed);
  memcpy(devIv_, ivSeed, sizeof(devIv_));
  sessionReady_ = true;
  freshRegistration_ = false;
  lastCallbackMs_ = millis();
  ++keyExchanges_;
  diagnostics_.keyExchange(millis());
  // Continue only existing bounded requests. An idle re-key is not a reason
  // to poll every outlet, and must not extend a request's deadline.
  for (int i = 0; i < 6; ++i) reads_[i].sessionChanged();
  Serial.printf("APC session established (%u)\n", keyExchanges_);
  server.send(200, "application/json", "{\"random_2\":" + jsonString(random2_) +
              ",\"time_2\":" + time2_ + "}");
}

bool ApcLan::encryptAndSign(const String& plain, String& enc, String& sign) {
  if (!sessionReady_ || plain.length() > 496) return false;
  uint8_t signature[32] = {};
  if (!hmacSha256(appSignKey_, sizeof(appSignKey_),
                  reinterpret_cast<const uint8_t*>(plain.c_str()), plain.length(), signature))
    return false;
  const size_t padded = (plain.length() + 15) & ~size_t(15);
  uint8_t input[512] = {};
  uint8_t output[512] = {};
  memcpy(input, plain.c_str(), plain.length());
  mbedtls_aes_context aes;
  mbedtls_aes_init(&aes);
  const int result = mbedtls_aes_setkey_enc(&aes, appCryptoKey_, 256) == 0
    ? mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_ENCRYPT, padded, appIv_, input, output)
    : -1;
  mbedtls_aes_free(&aes);
  if (result != 0) return false;
  enc = b64(output, padded);
  sign = b64(signature, sizeof(signature));
  return !enc.isEmpty() && !sign.isEmpty();
}

void ApcLan::handleCommands(WebServer& server) {
  if (pause_.active()) {
    if (fromStrip(server)) diagnostics_.record(ApcDiagnostics::CallbackRejected, millis(), -1, 0, 503);
    server.send(503, "application/json", "{}");
    return;
  }
  if (!fromStrip(server) || !sessionReady_) {
    if (fromStrip(server)) diagnostics_.record(ApcDiagnostics::CallbackRejected, millis(), -1, 0, 403);
    server.send(403, "application/json", "{}");
    return;
  }
  const uint32_t now = millis();
  diagnostics_.fetch(now);
  notifyFailures_ = 0;
  keepAliveDue_ = false;
  registrationProgress_ = true;
  continuationPending_ = false;
  notificationPending_ = false;
  sessionHasTraffic_ = true;
  bool isWrite;
  const int operation = nextOperation(now, isWrite);
  const int write = isWrite ? operation : -1;
  const int read = isWrite ? -1 : operation;
  String plain = "{\"seq_no\":" + String(sequence_) + ",\"data\":{";
  if (write >= 0) {
    plain += "\"properties\":[{\"property\":{\"base_type\":\"boolean\",\"value\":" +
      String(deliveries_[write].target) + ",\"metadata\":null,\"name\":" +
      jsonString(kNames[write]) + ",\"id\":" + jsonString(String(deliveries_[write].id)) + "}}]";
  } else if (read >= 0) {
    plain += "\"cmds\":[{\"cmd\":{\"method\":\"GET\",\"resource\":" +
      jsonString("property.json?name=" + String(kNames[read])) +
      ",\"uri\":\"/local_lan/property/datapoint.json\",\"data\":\"\",\"cmd_id\":" +
      String(nextReadId_) + "}}]";
  }
  plain += "}}";
  String enc, sign;
  if (!encryptAndSign(plain, enc, sign)) {
    diagnostics_.record(ApcDiagnostics::CallbackError, now, -1, 0, 500);
    server.send(500, "application/json", "{}");
    return;
  }
  // Sending the ciphertext is a delivery attempt, never physical confirmation.
  server.send(200, "application/json", "{\"enc\":" + jsonString(enc) +
              ",\"sign\":" + jsonString(sign) + "}");
  ++sequence_;
  lastCallbackMs_ = now;
  if (write >= 0) {
    // The strip can switch and then stop responding. Do not publish the
    // pre-write value as current, even after the command deadline expires.
    values_[write] = -1;
    deliveries_[write].sent(now);
    diagnostics_.record(ApcDiagnostics::WriteSent, now, write, deliveries_[write].id,
                        deliveries_[write].target);
    requestRead(write, deliveries_[write].id);
  } else if (read >= 0) {
    reads_[read].sent(nextReadId_++, now);
    diagnostics_.record(ApcDiagnostics::ReadSent, now, read, reads_[read].id);
  }
}

int ApcLan::continuationStatus(uint32_t now) {
  bool write;
  if (nextOperation(now, write) < 0) return 200;
  // Give the strip time to follow the response with its next fetch.
  continuationPending_ = true;
  continuationAt_ = now;
  return 206;
}

int ApcLan::acceptWriteAck(uint32_t now, uint32_t id, int status) {
  for (int i = 0; i < 6; ++i) {
    auto& command = deliveries_[i];
    if (!id || command.id != id) continue;
    diagnostics_.record(ApcDiagnostics::WriteAck, now, i, id, status);
    if (!command.waitingForAck(now) || now - command.queuedAt >= ApcDelivery::kLifetimeMs ||
        status < 200 || status >= 300) return 200;
    command.acknowledged = true;
    return continuationStatus(now);
  }
  diagnostics_.record(ApcDiagnostics::WriteAck, now, -1, id, status);
  return 200;
}

void ApcLan::deferTraffic(uint32_t milliseconds) {
  deferredAt_ = millis();
  deferMs_ = milliseconds;
  notifyDue_ = true;
}

void ApcLan::readRejected(uint32_t id, int status) {
  for (int i = 0; i < 6; ++i) {
    auto& read = reads_[i];
    if (!read.matches(id, millis())) continue;
    diagnostics_.record(ApcDiagnostics::ReadRejected, millis(), i, id, status);
    lastError_ = "state read rejected: HTTP " + String(status);
    ++callbackErrors_;
    if (status == 503) {
      // The strip answered; its session is usable. Back off the whole strip.
      read.sessionChanged();  // Requeue only this observation, retaining its budget.
      deferTraffic(2000 * read.attempts);
    } else {
      read.finish();
    }
    break;
  }
}

bool ApcLan::decryptAndVerify(const String& body, String& plain) {
  if (!sessionReady_ || body.length() > 2048) return false;
  cJSON* root = cJSON_Parse(body.c_str());
  cJSON* enc = root ? cJSON_GetObjectItemCaseSensitive(root, "enc") : nullptr;
  cJSON* sign = root ? cJSON_GetObjectItemCaseSensitive(root, "sign") : nullptr;
  uint8_t input[1024] = {}, output[1025] = {}, signature[32] = {}, expected[32] = {};
  size_t length = 0, signLength = 0;
  bool okay = cJSON_IsString(enc) && cJSON_IsString(sign) &&
    mbedtls_base64_decode(input, sizeof(input), &length,
      reinterpret_cast<const uint8_t*>(enc->valuestring), strlen(enc->valuestring)) == 0 &&
    length > 0 && length % 16 == 0 &&
    mbedtls_base64_decode(signature, sizeof(signature), &signLength,
      reinterpret_cast<const uint8_t*>(sign->valuestring), strlen(sign->valuestring)) == 0 &&
    signLength == sizeof(signature);
  cJSON_Delete(root);
  if (!okay) return false;
  uint8_t iv[16];
  memcpy(iv, devIv_, sizeof(iv));
  mbedtls_aes_context aes;
  mbedtls_aes_init(&aes);
  okay = mbedtls_aes_setkey_dec(&aes, devCryptoKey_, 256) == 0 &&
    mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_DECRYPT, length, iv, input, output) == 0;
  mbedtls_aes_free(&aes);
  if (!okay) return false;
  while (length && output[length - 1] == 0) --length;
  if (!hmacSha256(devSignKey_, sizeof(devSignKey_), output, length, expected)) return false;
  uint8_t difference = 0;
  for (size_t i = 0; i < sizeof(signature); ++i) difference |= signature[i] ^ expected[i];
  if (difference) return false;
  // Invalid signatures must not advance CBC state. Valid messages do, even if
  // their JSON shape is unknown to this firmware.
  memcpy(devIv_, iv, sizeof(devIv_));
  output[length] = 0;
  plain = String(reinterpret_cast<const char*>(output));
  return plain.length() == length;
}

void ApcLan::handleDatapoint(WebServer& server) {
  if (pause_.active()) {
    if (fromStrip(server)) diagnostics_.record(ApcDiagnostics::CallbackRejected, millis(), -1, 0, 503);
    server.send(503, "application/json", "{}");
    return;
  }
  if (!fromStrip(server)) {
    server.send(403, "application/json", "{}");
    return;
  }
  const uint32_t cmdId = static_cast<uint32_t>(strtoul(server.arg("cmd_id").c_str(), nullptr, 10));
  const int status = server.arg("status").toInt();
  if (server.arg("plain").isEmpty()) {
    // Older modules answer an unsupported read with an empty error callback.
    // Acknowledge it to prevent an endless callback retry; never call it state.
    if (status >= 400) readRejected(cmdId, status);
    server.send(200, "application/json", "{}");
    return;
  }
  String plain;
  if (!decryptAndVerify(server.arg("plain"), plain)) {
    ++callbackErrors_;
    diagnostics_.record(ApcDiagnostics::CallbackError, millis(), -1, cmdId, 400);
    lastError_ = "invalid callback signature or session";
    freshRegistration_ = true;
    notifyDue_ = true;
    server.send(400, "application/json", "{}");
    return;
  }
  lastCallbackMs_ = millis();
  sessionHasTraffic_ = true;
  diagnostics_.authenticated(millis(), cmdId);
  registrationProgress_ = true;
  if (status >= 400) {
    readRejected(cmdId, status);
    server.send(200, "application/json", "{}");
    return;
  }
  cJSON* root = cJSON_Parse(plain.c_str());
  cJSON* data = root ? cJSON_GetObjectItemCaseSensitive(root, "data") : nullptr;
  cJSON* ack = cJSON_GetObjectItemCaseSensitive(data, "ack_status");
  cJSON* ackId = cJSON_GetObjectItemCaseSensitive(data, "id");
  if (cJSON_IsNumber(ack) && cJSON_IsString(ackId)) {
    // An authenticated delivery acknowledgement can arrive after the caller
    // timed out. Preserve its command ID without treating it as switch state.
    const uint32_t id = strtoul(ackId->valuestring, nullptr, 10);
    const int response = acceptWriteAck(millis(), id, ack->valueint);
    cJSON_Delete(root);
    server.send(response, "application/json", "{}");
    return;
  }
  cJSON* name = data ? cJSON_GetObjectItemCaseSensitive(data, "name") : nullptr;
  cJSON* value = data ? cJSON_GetObjectItemCaseSensitive(data, "value") : nullptr;
  const int index = cJSON_IsString(name) ? propertyIndex(name->valuestring) : -1;
  const bool validValue = cJSON_IsBool(value) ||
    (cJSON_IsNumber(value) && (value->valuedouble == 0 || value->valuedouble == 1));
  if (index >= 0 && validValue && (status == 0 || (status >= 200 && status < 300))) {
    const uint8_t observed = cJSON_IsTrue(value) || (cJSON_IsNumber(value) && value->valueint == 1);
    acceptObservation(index, cmdId, observed);
  } else {
    diagnostics_.record(ApcDiagnostics::Ignored, millis(), index, cmdId, status);
  }
  cJSON_Delete(root);
  // This is an HTTP acknowledgement, not a new encrypted command. Echoing a
  // device-direction ciphertext can make the module reject it and re-key.
  server.send(continuationStatus(millis()), "application/json", "{}");
}

// Called only after signature, property, status and value validation.
void ApcLan::acceptObservation(int index, uint32_t cmdId, uint8_t observed) {
  const uint32_t now = millis();
  auto& read = reads_[index];
  auto& command = deliveries_[index];
  const bool current = read.matches(cmdId, now) &&
    (read.generation == 0 ? !command.pending() :
     read.generation == command.id && command.pending() &&
     (command.phase != ApcDelivery::Queued || now - read.issuedAt < ApcRead::kRetryMs) &&
     now - command.queuedAt < ApcDelivery::kLifetimeMs);
  if (cmdId && !current) {
    diagnostics_.record(ApcDiagnostics::Ignored, now, index, cmdId, 1);
    return;
  }
  values_[index] = observed;
  valueAt_[index] = now;
  diagnostics_.observe(now, index, cmdId, observed);
  if (!current) return;  // Unsolicited reports never authorize power changes.
  keepAliveDue_ = true;
  if (read.generation && command.phase == ApcDelivery::Queued) {
    if (observed == command.target) {
      command.phase = ApcDelivery::Confirmed;
      lastError_ = "";
      diagnostics_.record(ApcDiagnostics::AlreadySet, now, index, command.id, observed);
    } else {
      command.checked = true;
      checkedAt_[index] = now;
      diagnostics_.record(ApcDiagnostics::Checked, now, index, command.id, observed);
    }
  } else if (read.generation) {
    if (command.confirm(read.generation, observed)) {
      lastError_ = "";
    } else {
      diagnostics_.record(ApcDiagnostics::Mismatch, now, index, command.id, observed);
      // An acknowledged write may still be settling. Without an ACK, do
      // not repeat the Dec 17 burst of reads of the unchanged state.
      if (command.acknowledged && read.attempts < ApcRead::kMaxAttempts) {
        read.sessionChanged();
        deferTraffic(2000 * read.attempts);
        return;
      }
    }
  }
  read.finish();
  notifyDue_ = true;
}

int ApcLan::sendRegistration(const Registration& job) {
  // One short HTTP/1.1 request per connection. The callback target is
  // always this bridge. No outlet command is carried in the notification.
  char body[128], request[320];
  const int count = snprintf(body, sizeof(body),
      "{\"local_reg\":{\"uri\":\"/local_lan\",\"notify\":%d,\"ip\":\"%s\",\"port\":8080}}",
      job.fresh || job.keepAlive ? 0 : 1, job.local);
  if (count <= 0 || count >= int(sizeof(body))) return -100;
  const int bytes = snprintf(request, sizeof(request),
      "%s /local_reg.json HTTP/1.1\r\nHost: %s\r\nContent-Type: application/json\r\n"
      "Content-Length: %d\r\nConnection: close\r\n\r\n%s",
      job.fresh ? "POST" : "PUT", job.strip, count, body);
  if (bytes <= 0 || bytes >= int(sizeof(request))) return -100;
  IPAddress ip;
  if (!ip.fromString(job.strip)) return -100;
  WiFiClient client;
  const uint32_t start = millis();
  const uint32_t budget = job.fresh ? 7500 : 2300;
  if (!client.connect(ip, 80, job.fresh ? 5000 : 1500)) return -1;
  client.setNoDelay(true);
  if (client.write(reinterpret_cast<const uint8_t*>(request), bytes) != size_t(bytes)) {
    client.stop();
    return -3;
  }
  // Drain the headers, cap their size and use one deadline for the whole
  // exchange. A trickle of bytes cannot extend the worker's response wait.
  char prefix[13] = {};
  uint32_t tail = 0;
  int status = -11;
  for (size_t n = 0; n < 2048 && millis() - start < budget;) {
    if (!client.available()) {
      if (!client.connected()) { status = -5; break; }
      delay(1);
      continue;
    }
    const int c = client.read();
    if (c < 0) { status = -5; break; }
    if (n < sizeof(prefix)) prefix[n] = char(c);
    ++n;
    tail = (tail << 8) | uint8_t(c);
    if (tail != 0x0d0a0d0a) continue;
    status = -7;
    if ((!memcmp(prefix, "HTTP/1.1 ", 9) || !memcmp(prefix, "HTTP/1.0 ", 9)) &&
        prefix[9] >= '1' && prefix[9] <= '5' && prefix[10] >= '0' && prefix[10] <= '9' &&
        prefix[11] >= '0' && prefix[11] <= '9' && (prefix[12] == ' ' || prefix[12] == '\r'))
      status = (prefix[9]-'0') * 100 + (prefix[10]-'0') * 10 + prefix[11]-'0';
    break;
  }
  client.stop();
  return status;
}

void ApcLan::registrationWorker(void* context) {
  const auto& mailbox = *static_cast<Mailbox*>(context);
  for (;;) {
    Registration job;
    if (xQueueReceive(mailbox.jobs, &job, portMAX_DELAY) != pdTRUE) continue;
    const int status = sendRegistration(job);
    xQueueSend(mailbox.results, &status, portMAX_DELAY);
  }
}

bool ApcLan::startWorker() {
  if (mailbox_.jobs) return true;
  mailbox_.jobs = xQueueCreate(1, sizeof(Registration));
  mailbox_.results = xQueueCreate(1, sizeof(int));
  if (mailbox_.jobs && mailbox_.results &&
      xTaskCreate(registrationWorker, "apc-reg", 6144, &mailbox_, 1, nullptr) == pdPASS)
    return true;
  if (mailbox_.jobs) vQueueDelete(mailbox_.jobs);
  if (mailbox_.results) vQueueDelete(mailbox_.results);
  mailbox_ = {};
  return false;
}

void ApcLan::invalidateRegistration() {
  // Drain any old result before another request can start, even across
  // a pause/resume, Wi-Fi change or provisioning operation.
  discardResult_ = registering_;
  registrationProgress_ = false;
}

void ApcLan::registerLocal(bool fresh, bool keepAlive) {
  if (registering_ || !configured_ || WiFi.status() != WL_CONNECTED) return;
  Registration job{};
  stripIp_.toCharArray(job.strip, sizeof(job.strip));
  WiFi.localIP().toString().toCharArray(job.local, sizeof(job.local));
  job.fresh = fresh;
  job.keepAlive = keepAlive;
  registrationStarted_ = millis();
  diagnostics_.record(ApcDiagnostics::RegisterStart, registrationStarted_, -1,
                      fresh || keepAlive ? 0 : 1, fresh ? 1 : 0);
  registrationProgress_ = false;
  if (!startWorker() || xQueueSend(mailbox_.jobs, &job, 0) != pdTRUE) {
    lastRegisterMs_ = millis();
    lastRegisterStatus_ = -101;
    lastError_ = "registration worker unavailable";
    diagnostics_.registration(lastRegisterMs_, lastRegisterMs_ - registrationStarted_, -101);
    return;
  }
  registering_ = true;
  registeringFresh_ = fresh;
  registeringKeepAlive_ = keepAlive;
  discardResult_ = false;
  // A key exchange can now arrive BEFORE the HTTP response. Retire the
  // old session here, never on completion of a late POST.
  if (fresh) clearSession();
}

void ApcLan::pollRegistration() {
  int status;
  if (!registering_ || xQueueReceive(mailbox_.results, &status, 0) != pdTRUE) return;
  registering_ = false;
  const uint32_t now = millis();
  diagnostics_.registration(now, now - registrationStarted_, status);
  if (discardResult_) return;
  lastRegisterMs_ = now;
  if (registeringFresh_) lastFreshRegisterMs_ = now;
  const bool bothConnectsFailed = notifyFailures_ == 1 && lastRegisterStatus_ == -1 && status == -1;
  lastRegisterStatus_ = status;
  // A fetch or signed response supersedes the transport result. A bare
  // handshake still needs a notification and does not count as a fetch.
  if (registrationProgress_ || (registeringFresh_ && sessionReady_)) return;
  if (status != 202) lastError_ = "registration failed: " + String(status);
  if (registeringKeepAlive_) {
    // Maintenance is advisory. A failed idle PUT must not block new work
    // behind the 30 s re-registration limit while a session is still valid.
    if (status < 0) notifyFailures_ = 1;
    if (status >= 400) freshRegistration_ = true;
    return;
  }
  if (!registeringFresh_ && status < 0) {
    if (notifyFailures_ < 2) ++notifyFailures_;
    // No TCP connection on either attempt, hence neither PUT reached the
    // strip. A fetch resets notifyFailures_ and supersedes this result.
    // Discard the old authorization before waiting for the link to recover.
    if (bothConnectsFailed && sessionReady_ && !freshRegistration_) {
      bool write;
      const int i = nextOperation(now, write);
      if (i >= 0 && write && !rechecked_[i] && !deliveries_[i].attempts &&
          now - deliveries_[i].queuedAt < ApcDelivery::kLifetimeMs - 3000) {
        rechecked_[i] = true;
        deliveries_[i].checked = false;
        reads_[i].request(deliveries_[i].queuedAt, deliveries_[i].id);
        notifyFailures_ = 0;
        deferTraffic(3000);
      }
    }
    return;
  }
  notifyFailures_ = 0;
  if (status >= 400) freshRegistration_ = true;
  if (!registeringFresh_ && status == 202) {
    notificationPending_ = true;
    notificationAt_ = now;
  }
}

int ApcLan::nextOperation(uint32_t now, bool& write) const {
  write = false;
  if (deferMs_ && now - deferredAt_ < deferMs_) return -1;
  for (const auto& read : reads_) if (read.id) return -1;
  // Finish the issued write and its readback before touching another outlet.
  int firstWrite = -1, firstRead = -1;
  for (int i = 0; i < 6; ++i) {
    const auto& command = deliveries_[i];
    const auto& read = reads_[i];
    const bool readable = read.queued && read.withinLifetime(now) && read.attempts < ApcRead::kMaxAttempts;
    if (command.phase == ApcDelivery::Awaiting)
      return command.acknowledged && readable && read.generation == command.id &&
        now - command.queuedAt < ApcDelivery::kLifetimeMs ? i : -1;
    if (command.phase == ApcDelivery::Queued && now - command.queuedAt < ApcDelivery::kLifetimeMs &&
        (firstWrite < 0 || now - command.queuedAt > now - deliveries_[firstWrite].queuedAt ||
         (command.queuedAt == deliveries_[firstWrite].queuedAt && command.id < deliveries_[firstWrite].id))) firstWrite = i;
    if (firstRead < 0 && readable && !read.generation) firstRead = i;
  }
  if (firstWrite < 0) return firstRead;
  const auto& command = deliveries_[firstWrite];
  const auto& check = reads_[firstWrite];
  write = command.checked;
  // A command callback can run just before tick(). Never switch using a
  // state check which has already run out of time (Dec 22, request 21).
  if (write) return now - checkedAt_[firstWrite] < ApcRead::kRetryMs ? firstWrite : -1;
  return check.queued && check.generation == command.id && check.withinLifetime(now) &&
    check.attempts < ApcRead::kMaxAttempts ? firstWrite : -1;
}

void ApcLan::requestRead(int index, uint32_t generation) {
  if (generation && deliveries_[index].phase == ApcDelivery::Queued &&
      deliveries_[index].checked) return;
  if (reads_[index].active && reads_[index].generation == generation) return;
  reads_[index].request(millis(), generation);
  notifyDue_ = true;
}

void ApcLan::refreshStates() {
  diagnostics_.record(ApcDiagnostics::Refresh, millis());
  for (int i = 0; i < 6; ++i)
    requestRead(i, deliveries_[i].pending() ? deliveries_[i].id : 0);
  lastRefreshMs_ = millis();
}

void ApcLan::stopBatch(uint32_t now, int failed) {
  // After a missing response, do not open a new session and continue
  // switching other loads in a partially completed routine.
  const bool hadCheck = deliveries_[failed].checked;
  invalidateRegistration();
  for (int i = 0; i < 6; ++i) {
    auto& command = deliveries_[i];
    if (command.pending()) {
      diagnostics_.record(i == failed ? ApcDiagnostics::Unconfirmed : ApcDiagnostics::Cancelled,
                          now, i, command.id, command.attempts);
      command.phase = ApcDelivery::Unconfirmed;
      command.checked = false;
      values_[i] = -1;
    }
    reads_[i].finish();
  }
  lastError_ = String(kNames[failed]) + " request " + String(deliveries_[failed].id) +
    (!deliveries_[failed].attempts ? (hadCheck ? " write not fetched" : " state check timed out") :
     deliveries_[failed].acknowledged ? " readback failed" : " acknowledgement missing");
  failedAt_ = now;
  coolingDown_ = true;
  notifyDue_ = notificationPending_ = false;
  freshRegistration_ = true;
  clearSession();
  captureIncident(ApcDiagnostics::UnconfirmedWrite);
}

void ApcLan::tick() {
  const uint32_t sampleNow = millis();
  if (sampleNow - lastHeapSampleMs_ >= 1000) {
    freeHeapSample_ = ESP.getFreeHeap();
    lastHeapSampleMs_ = sampleNow;
  }
  diagnostics_.loop(sampleNow, freeHeapSample_);
  const bool networkConnected = WiFi.status() == WL_CONNECTED;
  if (!haveNetworkState_ || networkConnected != lastNetworkConnected_) {
    diagnostics_.record(ApcDiagnostics::NetworkState, millis(), -1, 0, networkConnected ? 1 : 0);
    haveNetworkState_ = true;
    lastNetworkConnected_ = networkConnected;
    invalidateRegistration();
    clearSession();
    notificationPending_ = false;
    freshRegistration_ = true;
    // One snapshot at startup/reconnect, not one on every session handshake.
    if (networkConnected && configured_ && !pause_.active()) refreshStates();
  }
  pollRegistration();
  if (pause_.expired(millis())) resume();
  if (pause_.active()) return;
  if (!configured_) return;
  const uint32_t now = millis();
  if (coolingDown_) {
    if (now - failedAt_ < kSessionMs) return;
    coolingDown_ = false;
  }
  if (sessionReady_ && now - lastCallbackMs_ >= kSessionMs) {
    clearSession();
    freshRegistration_ = true;
    notificationPending_ = false;
  }
  if (deferMs_ && now - deferredAt_ >= deferMs_) deferMs_ = 0;
  for (int i = 0; i < 6; ++i) {
    const auto prior = deliveries_[i].phase;
    if (prior == ApcDelivery::Queued && deliveries_[i].checked &&
        now - checkedAt_[i] >= ApcRead::kRetryMs) {
      stopBatch(now, i);
      return;
    }
    if (prior == ApcDelivery::Awaiting &&
        ((!deliveries_[i].acknowledged && !deliveries_[i].waitingForAck(now)) ||
         !reads_[i].active || now - deliveries_[i].queuedAt >= ApcDelivery::kLifetimeMs)) {
      stopBatch(now, i);
      return;
    }
    deliveries_[i].tick(now);
    if (prior == ApcDelivery::Queued && !deliveries_[i].checked && !reads_[i].active)
      deliveries_[i].phase = ApcDelivery::Unconfirmed;
    if (prior != deliveries_[i].phase && deliveries_[i].phase == ApcDelivery::Unconfirmed) {
      lastError_ = String(kNames[i]) + " request " + String(deliveries_[i].id) + " unconfirmed";
      diagnostics_.record(ApcDiagnostics::Unconfirmed, now, i, deliveries_[i].id, deliveries_[i].attempts);
      captureIncident(ApcDiagnostics::UnconfirmedWrite);
      if (reads_[i].generation == deliveries_[i].id) reads_[i].finish();
      Serial.printf("APC %s request %u unconfirmed after %u attempts; retries stopped\n",
        kNames[i], deliveries_[i].id, deliveries_[i].attempts);
    }
  }
  for (int i = 0; i < 6; ++i) {
    const auto progress = reads_[i].tick(now);
    if (progress == ApcRead::Retry) {
      if (deliveries_[i].phase == ApcDelivery::Queued &&
          reads_[i].generation == deliveries_[i].id) {
        diagnostics_.record(ApcDiagnostics::ReadRejected, now, i, reads_[i].generation, 408);
        stopBatch(now, i);
        return;
      }
      freshRegistration_ = true;
      notifyDue_ = true;
      diagnostics_.record(ApcDiagnostics::RetrySession, now, i, reads_[i].generation);
    } else if (progress == ApcRead::Expired) {
      diagnostics_.record(ApcDiagnostics::ReadRejected, now, i, reads_[i].generation, 408);
      // An idle strip is expected to have old observations in on-demand mode.
      // Capture missing observations only after an actual request fails.
      captureIncident(ApcDiagnostics::NoObservation);
    }
  }
  // Deadlines and callbacks keep running during slow or failed I/O.
  if (!networkConnected || registering_) return;
  bool write;
  const int operation = nextOperation(now, write);
  if (operation < 0) {
    if (!keepAliveDue_ || !sessionReady_ || freshRegistration_ || notificationPending_ ||
        now - lastCallbackMs_ < kKeepAliveMs || now - lastRegisterMs_ < kKeepAliveMs) return;
    for (int i = 0; i < 6; ++i)
      if (deliveries_[i].pending() || reads_[i].active) return;
    keepAliveDue_ = false;
    registerLocal(false, true);
    return;
  }
  // Let the strip follow a continuation before another registration.
  if (continuationPending_ && now - continuationAt_ < kFollowMs) return;
  // Registration acceptance and a key exchange do not mean that the strip
  // fetched work. Wait for the fetch before notifying again or re-keying.
  if (notificationPending_) {
    if (write || now - notificationAt_ < 5000) return;
    notificationPending_ = false;
    freshRegistration_ = true;
    notifyDue_ = true;
  }
  const uint32_t sinceRegister = now - lastRegisterMs_;
  const uint32_t sinceCallback = now - lastCallbackMs_;
  // A failed pickup notification may be retried once on a new connection
  // only while work is still pending. Any fetch consumes the notification.
  const bool rechecking = !write && rechecked_[operation] && !notifyFailures_ &&
    deliveries_[operation].phase == ApcDelivery::Queued;
  const bool retryPickup = (notifyFailures_ == 1 || rechecking) && sessionReady_ && !freshRegistration_;
  const uint32_t interval = retryPickup ? 500 :
    continuationPending_ ? kFollowMs :
    notifyDue_ && (lastRegisterStatus_ == 202 || registrationProgress_) ? 500 : 10000;
  if (lastRegisterMs_ && sinceRegister < interval) return;
  if (sessionReady_ && sinceCallback < (continuationPending_ ? kFollowMs : 500)) return;
  continuationPending_ = false;
  // A handshake is distinct from a completed command exchange. Space fresh
  // registrations even when the strip keeps handshaking without fetching.
  const bool canRekey = !lastFreshRegisterMs_ || now - lastFreshRegisterMs_ >= 30000;
  const bool fresh = freshRegistration_ || !sessionReady_;
  if (fresh) {
    // APC Home registers with notify:0. The strip starts the key exchange;
    // only a ready session can receive the separate command notification.
    if (canRekey) registerLocal(true);
    return;
  }
  notifyDue_ = false;
  registerLocal(false);
}

bool ApcLan::queue(const String& name, uint8_t value) {
  const int index = propertyIndex(name);
  if (!configured_ || index < 0 || value > 1) return false;
  if (coolingDown_ && millis() - failedAt_ < kSessionMs) return false;
  if (deliveries_[index].pending() && deliveries_[index].target == value &&
      millis() - deliveries_[index].queuedAt < ApcDelivery::kLifetimeMs) {
    diagnostics_.record(ApcDiagnostics::Duplicate, millis(), index, deliveries_[index].id, value);
    return true;
  }
  // A replacement must not race an earlier actuation still waiting for its ACK.
  if (deliveries_[index].waitingForAck(millis())) deferTraffic(ApcDelivery::kAckTimeoutMs);
  deliveries_[index].queue(nextRequestId_++, value, millis());
  rechecked_[index] = false;
  diagnostics_.record(ApcDiagnostics::Queued, millis(), index, deliveries_[index].id, value);
  reads_[index] = ApcRead();
  requestRead(index, deliveries_[index].id);
  // A previous observation is no longer evidence for this new target.
  values_[index] = -1;
  notifyDue_ = true;
  Serial.printf("APC %s request %u queued: %s\n", kNames[index], deliveries_[index].id,
    value ? "on" : "off");
  // The HTTP handler accepts locally, then tick() notifies after its response.
  // This avoids waiting on strip networking while the hub's request is open.
  return true;
}

void ApcLan::handleApi(WebServer& server) {
  const String path = server.uri();
  if (path == "/v1/apc" && server.method() == HTTP_GET) {
    server.send(200, "application/json", statusJson());
    return;
  }
  if ((path == "/v1/apc/diagnostics" || path == "/v1/apc/diagnostics/incident") &&
      server.method() == HTTP_GET) {
    if (path.endsWith("/incident") && !incidentAvailable_) {
      server.send(404, "application/json", "{\"error\":\"no captured incident\"}");
      return;
    }
    const uint32_t after = strtoul(server.arg("after").c_str(), nullptr, 10);
    uint32_t limit = strtoul(server.arg("limit").c_str(), nullptr, 10);
    if (!limit || limit > 16) limit = 16;
    server.send(200, "application/json", diagnosticsJson(path.endsWith("/incident")
      ? retainedTrace.trace : diagnostics_.data(), after, limit));
    return;
  }
  if (path == "/v1/apc/diagnostics/clear" && server.method() == HTTP_POST) {
    retainedTrace.magic = 0;
    incidentAvailable_ = false;
    server.send(200, "application/json", "{\"cleared\":true}");
    return;
  }
  if (path == "/v1/apc/pause" && server.method() == HTTP_POST) {
    const String secondsArg = server.arg("seconds");
    bool valid = !secondsArg.isEmpty() && secondsArg.length() <= 3;
    for (char c : secondsArg) if (c < '0' || c > '9') valid = false;
    const uint32_t seconds = strtoul(secondsArg.c_str(), nullptr, 10);
    if (!valid || !pause_.start(millis(), seconds)) {
      server.send(400, "application/json", "{\"error\":\"seconds must be 1..900\"}");
      return;
    }
    diagnostics_.record(ApcDiagnostics::Pause, millis(), -1, seconds);
    invalidateRegistration();
    for (int i = 0; i < 6; ++i) {
      if (deliveries_[i].pending()) {
        diagnostics_.record(ApcDiagnostics::Cancelled, millis(), i, deliveries_[i].id);
        deliveries_[i].phase = ApcDelivery::Unconfirmed;
      }
      reads_[i] = ApcRead();
      values_[i] = -1;
    }
    notifyDue_ = false;
    notificationPending_ = false;
    clearSession();
    server.send(200, "application/json", "{\"paused\":true}");
    return;
  }
  if (path == "/v1/apc/resume" && server.method() == HTTP_POST) {
    if (pause_.active()) resume();
    server.send(200, "application/json", "{\"paused\":false}");
    return;
  }
  if (pause_.active()) {
    server.send(503, "application/json", "{\"error\":\"APC paused for diagnostics\"}");
    return;
  }
  if (coolingDown_ && millis() - failedAt_ < kSessionMs) {
    server.send(503, "application/json", "{\"error\":\"APC response timeout, retry after cooldown\"}");
    return;
  }
  if (path == "/v1/apc/refresh" && server.method() == HTTP_POST) {
    if (server.hasArg("property")) {
      const int index = propertyIndex(server.arg("property"));
      if (index < 0) {
        server.send(400, "application/json", "{\"error\":\"invalid property\"}");
        return;
      }
      requestRead(index, deliveries_[index].pending() ? deliveries_[index].id : 0);
    } else {
      refreshStates();
    }
    server.send(202, "application/json", "{\"queued\":true}");
    return;
  }
  if (!path.startsWith("/v1/apc/") || server.method() != HTTP_POST) {
    server.send(404, "application/json", "{}");
    return;
  }
  const String rest = path.substring(strlen("/v1/apc/"));
  const int slash = rest.indexOf('/');
  const String name = slash >= 0 ? rest.substring(0, slash) : "";
  const String action = slash >= 0 ? rest.substring(slash + 1) : "";
  if (propertyIndex(name) < 0 || (action != "on" && action != "off")) {
    server.send(400, "application/json", "{\"error\":\"invalid switch\"}");
    return;
  }
  if (!queue(name, action == "on" ? 1 : 0)) {
    server.send(503, "application/json", "{\"error\":\"APC command unavailable\"}");
    return;
  }
  server.send(202, "application/json", "{\"queued\":true}");
}

String ApcLan::infoJson() const {
  String result = "{\"configured\":";
  result += configured_ ? "true" : "false";
  result += ",\"switches\":[";
  if (configured_) {
    for (int i = 0; i < 6; ++i) {
      if (i) result += ',';
      result += jsonString(kNames[i]);
    }
  }
  return result + "]}";
}

String ApcLan::statusJson() const {
  String result = "{\"connected\":";
  result += sessionReady_ && sessionHasTraffic_ && millis() - lastCallbackMs_ < 30000 ? "true" : "false";
  String pending;
  for (int i = 0; i < 6; ++i) if (deliveries_[i].pending()) { pending = kNames[i]; break; }
  result += ",\"pending\":" + jsonString(pending) + ",\"switches\":{";
  for (int i = 0; i < 6; ++i) {
    if (i) result += ',';
    result += jsonString(kNames[i]) + ':';
    result += values_[i] < 0 || millis() - valueAt_[i] >= 90000
      ? "null" : (values_[i] ? "true" : "false");
  }
  result += "},\"commands\":{";
  for (int i = 0; i < 6; ++i) {
    if (i) result += ',';
    const auto& command = deliveries_[i];
    result += jsonString(kNames[i]) + ":{\"id\":" + String(command.id) +
      ",\"requested\":" + (command.id ? (command.target ? "true" : "false") : "null") +
      ",\"status\":" + jsonString(command.status()) + ",\"attempts\":" + String(command.attempts) + "}";
  }
  result += "},\"diagnostics\":{\"lastRegisterStatus\":" + String(lastRegisterStatus_) +
    ",\"keyExchanges\":" + String(keyExchanges_) + ",\"callbackErrors\":" + String(callbackErrors_) +
    ",\"lastError\":" + jsonString(lastError_) + "},\"health\":{\"paused\":" +
    (pause_.active() ? "true" : "false") + ",\"readMode\":\"on_demand\",\"observationsStale\":" +
    (diagnostics_.stale(millis()) ? "true" : "false") + ",\"incidentAvailable\":" +
    (incidentAvailable_ ? "true" : "false") + "}";
  return result + "}";
}

void ApcLan::captureIncident(ApcDiagnostics::Reason reason) {
  if (incidentAvailable_) return;
  diagnostics_.record(ApcDiagnostics::Stall, millis(), -1, reason);
  retainedTrace.magic = 0;
  retainedTrace.trace = diagnostics_.snapshot(millis(), reason);
  retainedTrace.trace.protocol = protocolSnapshot();
  retainedTrace.checksum = apcTraceChecksum(retainedTrace.trace);
  retainedTrace.magic = kTraceMagic;  // Commit last; interrupted copies fail validation.
  incidentAvailable_ = true;
}

void ApcLan::resume() {
  pause_.stop();
  invalidateRegistration();
  clearSession();
  notificationPending_ = false;
  freshRegistration_ = true;
  lastRegisterMs_ = 0;
  lastFreshRegisterMs_ = 0;
  notifyDue_ = false;
  diagnostics_.resumed(millis());
  refreshStates();
}

String ApcLan::diagnosticsJson(const ApcTraceSnapshot& trace, uint32_t after, uint32_t limit) const {
  const auto protocol = trace.reason ? trace.protocol : protocolSnapshot();
  String result;
  result.reserve(6144);
  result = "{\"schema\":1,\"bootId\":" + String(trace.bootId) +
    ",\"currentBootId\":" + String(diagnostics_.data().bootId) +
    ",\"resetReason\":" + String(trace.resetReason) + ",\"session\":" + String(trace.session) +
    ",\"uptimeMs\":" + String(millis()) + ",\"capturedAtMs\":" + String(trace.capturedAtMs) +
    ",\"reason\":" + String(trace.reason) + ",\"incidentAvailable\":" +
    (incidentAvailable_ ? "true" : "false") + ",\"paused\":" + (pause_.active() ? "true" : "false") +
    ",\"pauseRemainingMs\":" + String(pause_.remaining(millis())) +
    ",\"wifiConnected\":" + (WiFi.status() == WL_CONNECTED ? "true" : "false") +
    ",\"freeHeap\":" + String(ESP.getFreeHeap()) +
    ",\"currentBootMinimumFreeHeap\":" + String(ESP.getMinFreeHeap()) +
    ",\"minimumFreeHeap\":" + String(trace.minimumFreeHeap) +
    ",\"maxLoopGapMs\":" + String(trace.maxLoopGapMs) +
    ",\"lastRegistrationDurationMs\":" + String(trace.lastRegistrationDurationMs) +
    ",\"maxRegistrationDurationMs\":" + String(trace.maxRegistrationDurationMs) +
    ",\"counters\":{\"registrations\":" + String(trace.registrations) +
    ",\"keyExchanges\":" + String(trace.keyExchanges) +
    ",\"commandFetches\":" + String(trace.commandFetches) +
    ",\"authenticatedCallbacks\":" + String(trace.authenticatedCallbacks) +
    ",\"acceptedObservations\":" + String(trace.acceptedObservations) + "},\"lastAtMs\":{\"keyExchange\":" +
    String(trace.lastKeyExchangeMs) + ",\"commandFetch\":" + String(trace.lastFetchMs) +
    ",\"authenticatedCallback\":" + String(trace.lastAuthenticatedMs) +
    ",\"observation\":" + String(trace.lastObservationMs) + "},\"protocol\":{\"sequence\":" +
    String(protocol.sequence) + ",\"registerStatus\":" + String(protocol.registerStatus) +
    ",\"lastRegisterMs\":" + String(protocol.lastRegisterMs) +
    ",\"lastCallbackMs\":" + String(protocol.lastCallbackMs) +
    ",\"lastRefreshMs\":" + String(protocol.lastRefreshMs) +
    ",\"sessionReady\":" + (protocol.sessionReady ? "true" : "false") +
    ",\"freshRegistration\":" + (protocol.freshRegistration ? "true" : "false") +
    ",\"notifyDue\":" + (protocol.notifyDue ? "true" : "false") + "},\"observations\":[";
  const uint32_t reference = trace.reason ? trace.capturedAtMs : millis();
  for (int i = 0; i < 6; ++i) {
    if (i) result += ',';
    result += "{\"property\":" + jsonString(kNames[i]) + ",\"ageMs\":";
    result += trace.observationMask & (1U << i) ? String(reference - trace.observationAtMs[i]) : "null";
    result += ",\"observed\":" + (protocol.observed[i] < 0 ? String("null") :
      String(protocol.observed[i] ? "true" : "false")) +
      ",\"writeId\":" + String(protocol.writeIds[i]) + ",\"target\":" + String(protocol.targets[i]) +
      ",\"phase\":" + String(protocol.phases[i]) + ",\"writeAttempts\":" + String(protocol.writeAttempts[i]) +
      ",\"readId\":" + String(protocol.readIds[i]) + ",\"readGeneration\":" + String(protocol.readGenerations[i]) +
      ",\"readAttempts\":" + String(protocol.readAttempts[i]) +
      ",\"readQueued\":" + (protocol.queuedReadMask & (1U << i) ? "true" : "false") + "}";
  }
  const uint32_t first = (trace.head + ApcTraceSnapshot::kCapacity - trace.count) % ApcTraceSnapshot::kCapacity;
  const uint32_t oldest = trace.count ? trace.events[first].number : 0;
  result += "],\"oldestEvent\":" + String(oldest) + ",\"totalEvents\":" + String(trace.totalEvents) +
    ",\"gap\":" + (after && oldest > after && oldest - after > 1 ? "true" : "false") + ",\"events\":[";
  uint32_t used = 0, cursor = after;
  bool more = false;
  for (uint32_t i = 0; i < trace.count; ++i) {
    const auto& event = trace.events[(first + i) % ApcTraceSnapshot::kCapacity];
    if (event.number <= after) continue;
    if (used == limit) { more = true; break; }
    if (used++) result += ',';
    result += "{\"number\":" + String(event.number) + ",\"atMs\":" + String(event.atMs) +
      ",\"session\":" + String(event.session) + ",\"kind\":" + jsonString(traceKind(event.kind)) +
      ",\"property\":" + (event.property >= 0 && event.property < 6 ? jsonString(kNames[event.property]) : "null") +
      ",\"request\":" + String(event.request) + ",\"detail\":" + String(event.detail) + "}";
    cursor = event.number;
  }
  return result + "],\"nextAfter\":" + String(cursor) + ",\"more\":" + (more ? "true" : "false") + "}";
}

ApcProtocolSnapshot ApcLan::protocolSnapshot() const {
  ApcProtocolSnapshot snapshot{};
  snapshot.sequence = sequence_;
  snapshot.lastRegisterMs = lastRegisterMs_;
  snapshot.lastCallbackMs = lastCallbackMs_;
  snapshot.lastRefreshMs = lastRefreshMs_;
  snapshot.registerStatus = lastRegisterStatus_;
  snapshot.sessionReady = sessionReady_;
  snapshot.freshRegistration = freshRegistration_;
  snapshot.notifyDue = notifyDue_;
  for (int i = 0; i < 6; ++i) {
    snapshot.writeIds[i] = deliveries_[i].id;
    snapshot.readIds[i] = reads_[i].id;
    snapshot.readGenerations[i] = reads_[i].generation;
    snapshot.phases[i] = deliveries_[i].phase;
    snapshot.writeAttempts[i] = deliveries_[i].attempts;
    snapshot.readAttempts[i] = reads_[i].attempts;
    snapshot.targets[i] = deliveries_[i].target;
    snapshot.observed[i] = values_[i];
    if (reads_[i].queued) snapshot.queuedReadMask |= uint8_t(1U << i);
  }
  return snapshot;
}
