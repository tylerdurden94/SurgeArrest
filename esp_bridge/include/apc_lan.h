#pragma once

#include <Arduino.h>
#include <WebServer.h>
#include <stdint.h>
#include "apc_delivery.h"
#include "apc_read.h"
#include "apc_diagnostics.h"

class ApcLan {
 public:
  void begin();
  bool provision(const String& ip, uint32_t keyId, const String& lanKey,
                 const String& apiToken);
  bool authorized(WebServer& server) const;
  bool configured() const { return configured_; }
  void tick();
  void handleKeyExchange(WebServer& server);
  void handleCommands(WebServer& server);
  void handleDatapoint(WebServer& server);
  void handleApi(WebServer& server);
  String infoJson() const;
  String statusJson() const;

 private:
  bool fromStrip(WebServer& server) const;
  // Only the main loop touches the bridge state. The network worker gets
  // copies of the two IPv4 addresses and the registration mode, no commands.
  struct Registration {
    char strip[16];
    char local[16];
    bool fresh;
    bool keepAlive;
  };
  struct Mailbox {
    QueueHandle_t jobs = nullptr;
    QueueHandle_t results = nullptr;
  } mailbox_;
  static int sendRegistration(const Registration& job);
  static void registrationWorker(void* context);
  bool startWorker();
  void registerLocal(bool fresh, bool keepAlive = false);
  void stopBatch(uint32_t now, int failed);
  // This strip reports keep_alive=30. Limit renewal to the end of a
  // successful user exchange, then let the mobile-style session go idle.
  static constexpr uint32_t kSessionMs = 30000;
  static constexpr uint32_t kKeepAliveMs = kSessionMs / 3;
  static constexpr uint32_t kFollowMs = 300;
  uint8_t notifyFailures_ = 0;
  uint8_t connectFailures_ = 0;
  bool repeatedOn_[6] = {};
  bool usedRepeat_[6] = {};
  static constexpr uint32_t kAckProbeMs = 2500;
  static constexpr uint32_t kFailurePauseMs = 3000;
  bool keepAliveDue_ = false;
  bool registeringKeepAlive_ = false;
  bool coolingDown_ = false;
  uint32_t failedAt_ = 0;
  void pollRegistration();
  void invalidateRegistration();
  bool registering_ = false;
  bool discardResult_ = false;
  bool registeringFresh_ = false;
  bool registrationProgress_ = false;
  uint32_t registrationStarted_ = 0;
  bool queue(const String& name, uint8_t value);
  bool encryptAndSign(const String& plain, String& enc, String& sign);
  bool decryptAndVerify(const String& body, String& plain);
  int nextOperation(uint32_t now, bool& write) const;
  int continuationStatus(uint32_t now);
  int acceptWriteAck(uint32_t now, uint32_t id, int status);
  void acceptObservation(int index, uint32_t cmdId, uint8_t observed);
  void deferTraffic(uint32_t milliseconds);
  void readRejected(uint32_t id, int status);
  void requestRead(int index, uint32_t generation);
  void refreshStates();
  void derive(uint8_t suffix, bool appDirection, uint8_t output[32]) const;
  void clearSession();
  void captureIncident(ApcDiagnostics::Reason reason);
  void resume();
  ApcProtocolSnapshot protocolSnapshot() const;
  String diagnosticsJson(const ApcTraceSnapshot& trace, uint32_t after, uint32_t limit) const;

  ApcDiagnostics diagnostics_;
  ApcPause pause_;
  bool incidentAvailable_ = false;
  bool haveNetworkState_ = false;
  bool lastNetworkConnected_ = false;
  uint32_t lastHeapSampleMs_ = 0;
  uint32_t freeHeapSample_ = 0;

  bool configured_ = false;
  bool sessionReady_ = false;
  bool sessionHasTraffic_ = false;
  bool continuationPending_ = false;
  bool notificationPending_ = false;
  String stripIp_;
  String lanKey_;
  String apiToken_;
  uint32_t keyId_ = 0;
  String random1_, random2_, time1_, time2_;
  uint8_t appSignKey_[32] = {};
  uint8_t appCryptoKey_[32] = {};
  uint8_t appIv_[16] = {};
  uint8_t devSignKey_[32] = {};
  uint8_t devCryptoKey_[32] = {};
  uint8_t devIv_[16] = {};
  uint32_t sequence_ = 1;
  ApcDelivery deliveries_[6];
  uint32_t nextRequestId_ = 1;
  uint32_t nextReadId_ = 1;
  ApcRead reads_[6];
  int8_t values_[6] = {-1, -1, -1, -1, -1, -1};
  uint32_t valueAt_[6] = {};
  uint32_t lastRegisterMs_ = 0;
  uint32_t notificationAt_ = 0;
  uint32_t lastFreshRegisterMs_ = 0;
  uint32_t continuationAt_ = 0;
  uint32_t deferredAt_ = 0;
  uint32_t deferMs_ = 0;
  uint32_t lastCallbackMs_ = 0;
  uint32_t lastRefreshMs_ = 0;
  uint32_t keyExchanges_ = 0;
  uint32_t callbackErrors_ = 0;
  int lastRegisterStatus_ = 0;
  String lastError_;
  bool notifyDue_ = false;
  bool freshRegistration_ = true;
};
